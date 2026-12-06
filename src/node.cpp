// Copyright (c) 2026 The CupidCoin developers. Distributed under the MIT license.
#include "cupid/node.hpp"
#include "cupid/fee_estimate.hpp"
#include "wallet_selection.hpp"
#include <algorithm>
#include <cerrno>
#include <cstring>
#include <fcntl.h>
#include <limits>
#include <numeric>
#include <type_traits>
#include <utility>
#include <unistd.h>

namespace cupid {
namespace {
std::filesystem::path checked_node_directory(std::filesystem::path directory,
                                             const std::optional<RestartAnchor>& anchor, bool indexed_state,
                                             OmittedBodyPolicy body_policy) {
    if (body_policy == OmittedBodyPolicy::allow_anchored && !anchor)
        throw Error("allowing omitted bodies requires a local restart anchor");
    if ((anchor || indexed_state) && (!std::filesystem::is_regular_file(directory / "chainstate.required") ||
                   !std::filesystem::is_regular_file(directory / "chainstate.sqlite")))
        throw Error("authenticated startup options require an existing chainstate directory");
    return directory;
}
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
void put64(Bytes& bytes, std::uint64_t value) {
    for (unsigned i = 0; i < 8; ++i) bytes.push_back(static_cast<Byte>(value >> (8 * i)));
}
std::span<const Byte> take_age(std::span<const Byte>& bytes, std::size_t size) {
    if (size > bytes.size()) throw Error("truncated mempool age file");
    const auto result = bytes.first(size);
    bytes = bytes.subspan(size);
    return result;
}
std::uint64_t get_age64(std::span<const Byte>& bytes) {
    const auto field = take_age(bytes, 8);
    std::uint64_t value = 0;
    for (unsigned i = 0; i < 8; ++i) value |= std::uint64_t{field[i]} << (8 * i);
    return value;
}
Hash get_age_hash(std::span<const Byte>& bytes) {
    Hash value{};
    const auto field = take_age(bytes, value.size());
    std::copy(field.begin(), field.end(), value.begin());
    return value;
}
constexpr std::array<Byte, 8> AGE_MAGIC{'C', 'U', 'P', 'P', 'O', 'O', 'L', 1};
constexpr std::string_view AGE_TAG = "CupidCoin/mempool-age/v1";
constexpr std::string_view POOL_TAG = "CupidCoin/mempool-file/v1";
constexpr std::size_t MAX_AGE_FILE = AGE_MAGIC.size() + 4 + Hash{}.size() + 4 +
    2 * (Hash{}.size() + 4 + MAX_MEMPOOL_TXS * 8) + Hash{}.size();

// Each snapshot describes an exact legacy pool file in its record order.
// Retaining the previous and proposed identities makes an interrupted pool
// replacement recoverable without a second transaction format.
struct AgeSnapshot {
    Hash file;
    std::vector<std::uint64_t> times;
    bool operator==(const AgeSnapshot&) const = default;
};
std::vector<AgeSnapshot> read_ages(const std::filesystem::path& path,
                                   std::uint32_t network, const Hash& genesis) {
    if (!std::filesystem::exists(path)) return {};
    const auto data = read_file(path, MAX_AGE_FILE);
    if (data.size() < AGE_MAGIC.size() + 4 + genesis.size() + 4 + genesis.size())
        throw Error("truncated mempool age file");
    std::span<const Byte> cursor(data);
    const auto payload = cursor.first(cursor.size() - genesis.size());
    const auto checksum = tagged_hash(AGE_TAG, payload);
    if (!std::ranges::equal(checksum, cursor.last(checksum.size())))
        throw Error("mempool age checksum mismatch");
    cursor = payload;
    if (!std::ranges::equal(AGE_MAGIC, take_age(cursor, AGE_MAGIC.size())))
        throw Error("unknown mempool age file format");
    if (get32(cursor) != network || get_age_hash(cursor) != genesis)
        throw Error("mempool age file belongs to another network or genesis");
    const auto count = get32(cursor);
    if (count == 0 || count > 2) throw Error("invalid mempool age snapshot count");
    std::vector<AgeSnapshot> snapshots;
    snapshots.reserve(count);
    for (std::uint32_t i = 0; i < count; ++i) {
        AgeSnapshot snapshot{get_age_hash(cursor), {}};
        const auto entries = get32(cursor);
        if (entries == 0 || entries > MAX_MEMPOOL_TXS)
            throw Error("invalid mempool age entry count");
        if (std::any_of(snapshots.begin(), snapshots.end(), [&](const auto& prior) {
                return prior.file == snapshot.file;
            })) throw Error("duplicate mempool age snapshot");
        snapshot.times.reserve(entries);
        for (std::uint32_t j = 0; j < entries; ++j) snapshot.times.push_back(get_age64(cursor));
        snapshots.push_back(std::move(snapshot));
    }
    if (!cursor.empty()) throw Error("trailing mempool age bytes");
    return snapshots;
}
void write_ages(const std::filesystem::path& path, std::uint32_t network, const Hash& genesis,
                std::span<const AgeSnapshot> snapshots) {
    Bytes data(AGE_MAGIC.begin(), AGE_MAGIC.end());
    put32(data, network);
    data.insert(data.end(), genesis.begin(), genesis.end());
    put32(data, static_cast<std::uint32_t>(snapshots.size()));
    for (const auto& snapshot : snapshots) {
        data.insert(data.end(), snapshot.file.begin(), snapshot.file.end());
        put32(data, static_cast<std::uint32_t>(snapshot.times.size()));
        for (const auto time : snapshot.times) put64(data, time);
    }
    const auto checksum = tagged_hash(AGE_TAG, data);
    data.insert(data.end(), checksum.begin(), checksum.end());
    write_file_atomic(path, data);
}
const AgeSnapshot* find_ages(std::span<const AgeSnapshot> snapshots, const Hash& file,
                            std::size_t count) {
    for (const auto& snapshot : snapshots) {
        if (snapshot.file != file) continue;
        if (snapshot.times.size() != count) throw Error("mempool age count mismatch");
        return &snapshot;
    }
    return nullptr;
}
Bytes encode_pending(std::span<const Transaction> transactions) {
    Bytes data;
    put32(data, static_cast<std::uint32_t>(transactions.size()));
    for (const auto& tx : transactions) {
        const auto encoded = encode_transaction(tx);
        put32(data, static_cast<std::uint32_t>(encoded.size()));
        data.insert(data.end(), encoded.begin(), encoded.end());
    }
    if (data.size() > MAX_MEMPOOL_BYTES) throw Error("mempool byte limit exceeded");
    return data;
}
void sync_pending_directory(const std::filesystem::path& directory) {
    const int fd = ::open(directory.c_str(), O_RDONLY | O_DIRECTORY | O_CLOEXEC);
    if (fd < 0) throw Error(std::string("open pending directory: ") + std::strerror(errno));
    const int result = ::fsync(fd);
    const int saved = errno;
    ::close(fd);
    if (result < 0) throw Error(std::string("sync pending directory: ") + std::strerror(saved));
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

Transaction unsigned_base(const Transaction& tx) {
    Transaction result{tx.version, tx.network, tx.coinbase, tx.lock_height,
                       tx.coinbase_height, tx.coinbase_nonce, {}, tx.outputs};
    result.inputs.reserve(tx.inputs.size());
    for (const auto& input : tx.inputs)
        result.inputs.push_back({input.previous, input.sequence, {}, {}});
    return result;
}
}

Node::Node(std::filesystem::path directory, ConsensusParams params, ChainstateMode mode,
           MempoolLimits limits, MempoolClock clock, std::optional<RestartAnchor> anchor, bool disk_selected,
           OmittedBodyPolicy body_policy, const std::optional<VerifiedMetadataRestart>& verified_restart)
    : directory_(checked_node_directory(std::move(directory), anchor,
                                        verified_restart.has_value() || disk_selected || mode == ChainstateMode::indexed_metadata ||
                                        mode == ChainstateMode::block_metadata ||
                                        mode == ChainstateMode::separate_bodies, body_policy)), chain_(params),
      log_(directory_, chain_.tip(), params.network), chainstate_(directory_, params), limits_(limits),
      clock_(std::move(clock)), fee_estimator_(directory_ / "fee-estimator.dat") {
    if (limits_.max_transactions == 0 || limits_.max_transactions > MAX_MEMPOOL_TXS ||
        limits_.max_bytes < 4 || limits_.max_bytes > MAX_MEMPOOL_BYTES ||
        limits_.max_age_seconds == 0 || !clock_)
        throw Error("invalid mempool policy limits");
    chainstate_.load(chain_, log_, mode, anchor, disk_selected, body_policy, verified_restart);
    load_pending();
    // Bind observations to the exact consensus configuration and local policy,
    // including custom regtest parameters that may share a genesis hash.
    Bytes policy;
    put32(policy, params.network);
    put32(policy, params.pow_limit_bits);
    put64(policy, params.target_spacing);
    put64(policy, params.retarget_interval);
    put64(policy, params.halving_interval);
    put64(policy, params.coinbase_maturity);
    put64(policy, params.genesis_timestamp);
    put64(policy, params.max_future_seconds);
    policy.push_back(params.no_retarget ? 1 : 0);
    policy.push_back(params.asert ? 1 : 0);
    if (params.asert) {
        put64(policy, params.asert->half_life);
        put32(policy, params.asert->initial_bits);
    }
    put64(policy, limits_.max_transactions);
    put64(policy, limits_.max_bytes);
    put64(policy, limits_.max_age_seconds);
    fee_estimator_.load(chain_, pending_.scores, tagged_hash("CupidCoin/confirmation-fee-policy/v1", policy));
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
    chain_.visit_arrivals([&](const Hash& id) {
        const auto block = this->block(id);
        verified.add(block, std::max(unix_time(), block.header.timestamp));
        const auto& original = chain_.entry(id);
        const auto& checked = verified.entry(id);
        if (encode_header(original.header) != encode_header(checked.header) ||
            original.body_hash != checked.body_hash ||
            original.work != checked.work || *chain_.delta(id) != *verified.delta(id))
            throw Error("cached side-branch work or ledger delta differs from full validation");
    });
    compare_replayed_state(verified);
}

void Node::compare_replayed_state(const Chain& verified) const {
    chainstate_.require_usable();
    if (verified.disk_selected() || !verified.same_arrivals(chain_) ||
        verified.tip() != chain_.tip() || verified.work() != chain_.work() ||
        verified.selected_counts() != chain_.selected_counts() ||
        (!chain_.disk_selected() && verified.ledger() != chain_.ledger()))
        throw Error("cached chainstate differs from full validation");
    chainstate_.verify_branch_state(verified);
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

void Node::erase_pending(PendingState& state, std::size_t index) {
    for (const auto& input : state.transactions[index].inputs) state.reserved.erase(input.previous);
    state.bytes -= state.scores[index].bytes;
    state.transactions.erase(state.transactions.begin() + static_cast<std::ptrdiff_t>(index));
    state.scores.erase(state.scores.begin() + static_cast<std::ptrdiff_t>(index));
}
bool Node::expired(std::uint64_t admitted_at, std::uint64_t now) const {
    return now >= admitted_at && now - admitted_at >= limits_.max_age_seconds;
}
bool Node::needs_pending_maintenance(std::uint64_t now) const {
    return std::any_of(pending_.scores.begin(), pending_.scores.end(), [&](const auto& score) {
        return score.admitted_at > now || expired(score.admitted_at, now);
    });
}
void Node::prune_pending(PendingState& state, std::uint64_t now) const {
    for (std::size_t i = state.scores.size(); i-- > 0;) {
        if (expired(state.scores[i].admitted_at, now)) erase_pending(state, i);
        else state.scores[i].admitted_at = std::min(state.scores[i].admitted_at, now);
    }
}
bool Node::admit_pending(PendingState& state, const Transaction& tx, const Hash& id, Amount fee,
                         std::uint64_t admitted_at) const {
    const PendingScore incoming{id, fee, encode_transaction(tx).size() + 4, admitted_at};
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
            erase_pending(state, i);
        }
    }
    state.transactions.push_back(tx);
    state.scores.push_back(incoming);
    for (const auto& input : tx.inputs) state.reserved.insert(input.previous);
    state.bytes = bytes + incoming.bytes;
    return true;
}

void Node::reconsider_pending(PendingState& result, const Transaction& tx,
                              const CoinView& view, std::uint64_t selected_height,
                              std::uint64_t admitted_at, std::uint64_t now) const {
    if (selected_height == std::numeric_limits<std::uint64_t>::max() ||
        tx.coinbase || expired(admitted_at, now)) return;
    const auto height = selected_height + 1;
    const auto id = transaction_id(tx);
    if (std::any_of(result.scores.begin(), result.scores.end(),
                    [&](const auto& score) { return score.id == id; })) return;
    if (std::any_of(tx.inputs.begin(), tx.inputs.end(), [&](const TxInput& input) {
            return result.reserved.contains(input.previous);
        })) return;
    Amount fee;
    try {
        fee = check_transaction(tx, view, height, chain_.params());
    } catch (const ConsensusViolation&) {
        // A new tip can spend an input or make a reward immature again.
        return;
    }
    (void)admit_pending(result, tx, id, fee, std::min(admitted_at, now));
}

void Node::save_pending(const PendingState& state, std::uint64_t now, bool* renamed) {
    if (renamed) *renamed = false;
    const auto data = encode_pending(state.transactions);
    const auto file = directory_ / "mempool.dat";
    const auto age_file = directory_ / "mempool.age";
    const auto& genesis = chain_.genesis_id();
    const auto network = chain_.params().network;
    std::optional<Bytes> old;
    if (std::filesystem::exists(file)) old = read_file(file, MAX_MEMPOOL_BYTES);
    std::size_t old_count = 0;
    if (old) {
        std::span<const Byte> cursor(*old);
        old_count = get32(cursor);
        if (old_count > MAX_MEMPOOL_TXS) throw Error("mempool count limit exceeded");
    }
    const bool same_file = old && *old == data;
    // A prior rename may have been visible without its directory sync. Before
    // replacing the two age snapshots, make the observed old identity durable.
    // A newly opened Node cannot know how its predecessor stopped.
    if (old && !pending_directory_synced_) {
        sync_pending_directory(directory_);
        pending_directory_synced_ = true;
    }
    if (old_count != 0 || !state.transactions.empty()) {
        const auto saved = read_ages(age_file, network, genesis);
        std::vector<AgeSnapshot> publication;
        AgeSnapshot next{tagged_hash(POOL_TAG, data), {}};
        next.times.reserve(state.scores.size());
        for (const auto& score : state.scores) next.times.push_back(score.admitted_at);
        if (old_count != 0) {
            const auto digest = same_file ? next.file : tagged_hash(POOL_TAG, *old);
            const auto* previous = find_ages(saved, digest, old_count);
            if (same_file && previous && *previous == next) return;
            if (!same_file) {
                // Preserve the file actually on disk, including after an earlier
                // unsuccessful or interrupted publication. Untracked legacy
                // entries have no age before our first observation.
                if (previous) publication.push_back(*previous);
                else publication.push_back({digest, std::vector<std::uint64_t>(old_count, now)});
            }
        }
        if (!next.times.empty()) publication.push_back(std::move(next));
        pending_directory_synced_ = false;
        write_ages(age_file, network, genesis, publication);
    }
    // If the bytes did not change, the age file is the only publication.
    if (!same_file) {
        pending_directory_synced_ = false;
        write_file_atomic(file, data, renamed);
    }
    pending_directory_synced_ = true;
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
    const auto now = clock_();
    const auto ages = read_ages(directory_ / "mempool.age", chain_.params().network, chain_.genesis_id());
    const auto* snapshot = find_ages(ages, tagged_hash(POOL_TAG, data), count);
    PendingState restored;
    chainstate_.with_coin_view(chain_, [&](const CoinView& view) {
        for (std::size_t i = 0; i < records.size(); ++i) {
            const auto tx = decode_transaction(records[i]);
            reconsider_pending(restored, tx, view, chain_.tip_header().height,
                               snapshot ? snapshot->times[i] : now, now);
        }
    });
    if (restored.transactions.size() != count || !snapshot ||
        std::any_of(snapshot->times.begin(), snapshot->times.end(), [&](auto time) { return time > now; }))
        save_pending(restored, now);
    pending_ = std::move(restored);
}

void Node::publish_pending(PendingState candidate, std::uint64_t now, std::optional<Hash> newly_admitted) {
    try {
        fee_estimator_.before_pool_change();
        save_pending(candidate, now);
    } catch (...) {
        fee_estimator_.unavailable(chain_.tip_header().height);
        throw;
    }
    pending_ = std::move(candidate);
    fee_estimator_.published(chain_, pending_.scores, newly_admitted);
}

ChainChange Node::accept_block(const Block& block, std::uint64_t now) {
    chainstate_.require_usable();
    static_assert(std::is_nothrow_move_assignable_v<PendingState>);
    PendingState prepared_pending;
    std::uint64_t observed_at = 0;
    bool reorganization = false;
    auto change = chainstate_.accept_block(chain_, block, now,
        [this, &prepared_pending, &observed_at, &reorganization](const ChainUpdate& update) {
            if (update.tip_changed) {
                reorganization = !update.disconnect.empty();
                observed_at = clock_();
                for (std::size_t i = 0; i < pending_.transactions.size(); ++i)
                    reconsider_pending(prepared_pending, pending_.transactions[i],
                                       update.selected_view, update.selected_height,
                                       pending_.scores[i].admitted_at, observed_at);
                // Preserve ancestor-to-tip priority. Only admitted transactions
                // need to survive the lifetime of their disconnected body.
                for (auto i = update.disconnect.size(); i != 0; --i) {
                    const auto disconnected = this->block(update.disconnect.at(i - 1));
                    for (const auto& tx : disconnected.transactions)
                        reconsider_pending(prepared_pending, tx, update.selected_view,
                                           update.selected_height, observed_at, observed_at);
                }
            }
        });
    if (change.tip_changed) {
        // Both Chain and policy state were prepared before durability. Publishing
        // this state cannot allocate; its separate file is written afterward.
        pending_ = std::move(prepared_pending);
        try { save_pending(pending_, observed_at); }
        catch (const Error& e) {
            fee_estimator_.unavailable(chain_.tip_header().height);
            throw Error(std::string("block was saved, but mempool persistence failed: ") + e.what());
        }
        catch (...) {
            fee_estimator_.unavailable(chain_.tip_header().height);
            throw;
        }
        fee_estimator_.published(chain_, pending_.scores, std::nullopt, !reorganization, reorganization);
    }
    return change;
}

std::size_t Node::try_accept_losing_batch(std::span<const Block> blocks, std::uint64_t now) {
    try {
        return chainstate_.accept_losing_batch(chain_, blocks, now);
    } catch (const ConsensusViolation&) {
        // The staged attempt has no durable prefix. Only a definite consensus
        // rejection permits per-block fallback, and failed cleanup must not be
        // mistaken for a retryable validation result.
        chainstate_.require_usable();
        return 0;
    }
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
    bool confirmed = false;
    if (chain_.disk_selected()) chainstate_.with_coin_view(chain_, [&](const CoinView& view) {
        confirmed = view.contains_transaction(id);
    });
    else confirmed = chain_.ledger().transaction_ids.contains(id);
    if (confirmed) status = TransactionStatus::confirmed;
    else if (pending_transaction(id)) status = TransactionStatus::pending;
    return {chain_.tip(), chain_.tip_header().height, status};
}

PaymentObservation Node::payment_status(const Transaction& tx) const {
    if (tx.network != chain_.params().network || tx.coinbase || tx.inputs.empty() || tx.inputs.size() > MAX_INPUTS)
        throw Error("Payment status requires a payment for the selected network");
    const auto id = transaction_id(tx);
    PaymentObservation result{{chain_.tip(), chain_.tip_header().height, TransactionStatus::unknown}, std::nullopt};
    chainstate_.with_coin_view(chain_, [&](const CoinView& view) {
        if (view.contains_transaction(id)) {
            result.transaction.status = TransactionStatus::confirmed;
            return;
        }
        if (pending_transaction(id)) {
            result.transaction.status = TransactionStatus::pending;
            return;
        }
        result.inputs = PaymentInputState::present;
        for (const auto& input : tx.inputs) {
            if (!view.coin(input.previous)) {
                result.inputs = PaymentInputState::missing;
                return;
            }
            if (pending_.reserved.contains(input.previous)) result.inputs = PaymentInputState::reserved;
        }
    });
    return result;
}

ConfirmationFeeEstimate Node::estimate_confirmation_fee(std::uint64_t target, std::optional<Hash> expected_tip) const {
    chainstate_.require_usable();
    return fee_estimator_.estimate(chain_, pending_.scores, target, expected_tip);
}

Hash Node::submit(const Transaction& tx) {
    chainstate_.require_usable();
    const auto id = transaction_id(tx);
    Amount fee = 0;
    chainstate_.with_coin_view(chain_.tip(), [&](const CoinView& view) {
        fee = check_transaction(tx, view, next_height(chain_), chain_.params());
    });
    // A failed read or snapshot cleanup must precede every pending-state change.
    const auto now = clock_();
    const bool maintenance = needs_pending_maintenance(now);
    if (!maintenance && pending_transaction(id)) return id;
    if (!maintenance) {
        for (const auto& input : tx.inputs)
            if (pending_.reserved.contains(input.previous))
                throw Error("input already reserved by a pending transaction");
    }
    auto candidate = pending_;
    prune_pending(candidate, now);
    for (const auto& score : candidate.scores) {
        if (score.id != id) continue;
        publish_pending(std::move(candidate), now);
        return id;
    }
    if (maintenance) {
        for (const auto& input : tx.inputs)
            if (candidate.reserved.contains(input.previous))
                throw Error("input already reserved by a pending transaction");
    }
    if (!admit_pending(candidate, tx, id, fee, now)) throw Error("mempool limit or insufficient fee rate");
    publish_pending(std::move(candidate), now, id);
    return id;
}

Hash Node::replace_pending(const Hash& old_id, const Transaction& tx, const Hash& expected_id,
                           Amount expected_fee) {
    chainstate_.require_usable();
    const auto id = transaction_id(tx);
    if (id != expected_id || id == old_id || expected_fee > MAX_MONEY)
        throw Error("replacement does not match the reviewed IDs or fee");
    const auto found = std::ranges::find(pending_.scores, old_id, &PendingScore::id);
    if (found == pending_.scores.end() || pending_transaction(id))
        throw Error("replacement requires exactly one currently pending target and a new ID");
    const auto index = static_cast<std::size_t>(found - pending_.scores.begin());
    const auto now = clock_();
    if (expired(found->admitted_at, now)) throw Error("replacement target has expired");
    const auto& original = pending_.transactions[index];
    if (tx.inputs.size() != original.inputs.size()) throw Error("replacement must spend the same confirmed inputs");
    std::set<OutPoint> inputs;
    for (const auto& input : original.inputs) inputs.insert(input.previous);
    for (const auto& input : tx.inputs)
        if (inputs.erase(input.previous) != 1) throw Error("replacement must spend the same confirmed inputs");
    Amount fee = 0;
    chainstate_.with_coin_view(chain_.tip(), [&](const CoinView& view) {
        fee = check_transaction(tx, view, next_height(chain_), chain_.params());
    });
    if (fee != expected_fee) throw Error("replacement fee differs from the approved absolute fee");
    const PendingScore incoming{id, fee, encode_transaction(tx).size() + 4, now};
    if (fee <= found->fee || fee - found->fee < incoming.bytes * REPLACEMENT_INCREMENT_PER_BYTE ||
        !higher_fee_rate(incoming, *found))
        throw Error("replacement requires a higher absolute fee, fee rate and incremental framed-byte fee");
    if (incoming.bytes > limits_.max_bytes - (pending_.bytes - found->bytes))
        throw Error("replacement exceeds the mempool byte limit without unrelated eviction");

    auto candidate = pending_;
    erase_pending(candidate, index);
    if (!admit_pending(candidate, tx, id, fee, now)) throw Error("replacement exceeds the mempool limit");
    // The old snapshot must describe the actual durable file and ages. A
    // previous unrelated publication may have failed after its rename.
    const auto old_data = encode_pending(pending_.transactions);
    if (read_file(directory_ / "mempool.dat", MAX_MEMPOOL_BYTES) != old_data)
        throw Error("pending file differs from the live pool; reopen the node before replacing");
    const auto ages = read_ages(directory_ / "mempool.age", chain_.params().network, chain_.genesis_id());
    const auto* old_ages = find_ages(ages, tagged_hash(POOL_TAG, old_data), pending_.scores.size());
    if (!old_ages || !std::ranges::equal(old_ages->times, pending_.scores, {}, std::identity{}, &PendingScore::admitted_at))
        throw Error("pending ages differ from the live pool; reopen the node before replacing");
    sync_pending_directory(directory_);
    pending_directory_synced_ = true;
    auto next_estimator = fee_estimator_.stage_replacement(chain_, pending_.scores, candidate.scores, id);
    static_assert(std::is_nothrow_move_assignable_v<PendingState>);
    static_assert(std::is_nothrow_move_assignable_v<ConfirmationFeeEstimator>);
    const auto publish = [&]() noexcept {
        pending_ = std::move(candidate);
        fee_estimator_ = std::move(next_estimator);
    };
    bool renamed = false;
    try {
        save_pending(candidate, now, &renamed);
    } catch (const Error& error) {
        if (renamed) {
            publish();
            throw ReplacementPublicationUncertain(std::string("replacement published but durability is uncertain; check both IDs: ") + error.what());
        }
        throw;
    } catch (...) {
        if (renamed) publish();
        throw;
    }
    publish();
    return id;
}

std::size_t Node::expire_pending() {
    chainstate_.require_usable();
    const auto now = clock_();
    if (!needs_pending_maintenance(now)) return 0;
    auto candidate = pending_;
    prune_pending(candidate, now);
    const auto removed = pending_.transactions.size() - candidate.transactions.size();
    publish_pending(std::move(candidate), now);
    return removed;
}

Block Node::mining_template(const Hash& reward_owner, std::uint64_t now) const {
    chainstate_.require_usable();
    if (is_zero(reward_owner)) throw Error("reward owner must be nonzero");
    const auto parent = chain_.tip();
    const auto height = next_height(chain_);
    const auto headers = chain_.validation_ancestry(parent);
    const auto median = median_time(headers);
    if (median == std::numeric_limits<std::uint64_t>::max()) throw Error("timestamp exhausted");
    const auto timestamp = std::max(now, median + 1);
    if (timestamp_too_far_in_future(timestamp, now, chain_.params()))
        throw Error("no mining timestamp within the future-time limit; wait for the clock");
    Block block;
    block.header.network = chain_.params().network;
    block.header.previous = parent;
    block.header.height = height;
    block.header.timestamp = timestamp;
    block.header.bits = required_bits(headers, chain_.params());
    Transaction reward;
    reward.network = chain_.params().network;
    reward.coinbase = true;
    reward.coinbase_height = height;
    block.transactions.push_back(reward);
    Amount fees = 0;
    const auto observed_at = clock_();
    chainstate_.with_coin_view(parent, [&](const CoinView& view) {
        // Derive mining order and fees from validated transactions in one snapshot.
        auto scores = pending_.scores;
        std::vector<std::size_t> order;
        order.reserve(scores.size());
        for (std::size_t i = 0; i < scores.size(); ++i) {
            if (expired(scores[i].admitted_at, observed_at)) continue;
            const auto& tx = pending_.transactions[i];
            const auto fee = check_transaction(tx, view, height, chain_.params());
            scores[i] = {transaction_id(tx), fee, encode_transaction(tx).size() + 4,
                         scores[i].admitted_at};
            order.push_back(i);
        }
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
    return balances_with_work(owner, disk_owner_scan_budget());
}

std::function<void()> Node::disk_owner_scan_budget() const {
    if (!chain_.disk_selected()) return {};
    return [remaining = MAX_DISK_OWNER_SCAN_NODES,
            deadline = std::chrono::steady_clock::now() + DISK_OWNER_SCAN_TIME]() mutable {
        if (remaining == 0 || std::chrono::steady_clock::now() >= deadline)
            throw Error("disk-selected owner scan budget exceeded");
        --remaining;
    };
}

WalletBalance Node::balances_with_work(const Hash& owner, const std::function<void()>& charge) const {
    chainstate_.require_usable();
    WalletBalance result;
    const auto height = next_height(chain_);
    chainstate_.for_owner_coins(chain_, owner, [&](const OutPoint&, const Coin& coin) {
        if (coin.height >= height) throw CoinViewError("owner coin height exceeds selected tip");
        if (coin.output.amount > MAX_MONEY - result.confirmed) throw Error("balance exceeds money range");
        result.confirmed += coin.output.amount;
        if (!coin.coinbase || height - coin.height >= chain_.params().coinbase_maturity)
            result.mature_next_block += coin.output.amount;
    }, charge);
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
    auto disk_charge = disk_owner_scan_budget();
    const auto charge = [&] {
        check_preparation_deadline(budget);
        if (visited == budget.coin_rows) throw Error("payment preparation coin-row budget exceeded");
        ++visited;
        if (disk_charge) disk_charge();
    };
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
            }, charge);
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

PaymentRequest Node::prepare_payment_batches_economical(const PaymentOwnerPages& next, const Hash& change_owner,
        const Hash& recipient, Amount amount, const EconomicalPaymentPolicy& policy,
        const PaymentPreparationLimits& budget) const {
    const auto& selected = chain();
    if (!supported_test_network(selected.params().network) || is_zero(recipient) || is_zero(change_owner) || !next)
        throw Error("invalid economical payment recipient, change, stream or network");
    const auto tip = selected.tip();
    const auto height = next_height(selected);
    EconomicalCoinSelector selector(amount, policy, budget.parent_blocks);
    std::size_t owner_count = 0, visited = 0;
    bool found_change = false;
    const auto deadline = [&] { check_preparation_deadline(budget); };
    auto disk_charge = disk_owner_scan_budget();
    const auto charge = [&] {
        deadline();
        if (visited == budget.coin_rows) throw Error("payment preparation coin-row budget exceeded");
        ++visited;
        if (disk_charge) disk_charge();
    };
    deadline();
    while (const auto page = next()) {
        if (chain().tip() != tip) throw Error("payment selection tip changed");
        if (page->values().size() > MAX_PAYMENT_OWNER_STREAM - owner_count)
            throw Error("payment owner stream exceeds supported limit");
        owner_count += page->values().size();
        found_change = found_change || page->contains(change_owner);
        for (const auto& owner : page->values()) {
            deadline();
            chainstate_.visit_owner_coins_while(selected, owner, [&](const OutPoint& point, const Coin& coin) {
                if (coin.height >= height) throw CoinViewError("owner coin height exceeds selected tip");
                if (!pending_.reserved.contains(point) &&
                    (!coin.coinbase || height - coin.height >= selected.params().coinbase_maturity))
                    selector.add(point, coin);
                return true;
            }, charge);
        }
    }
    deadline();
    if (chain().tip() != tip) throw Error("payment selection tip changed");
    if (!found_change) throw Error("payment change owner is absent from owner stream");
    const auto chosen = selector.finish(deadline);
    PaymentSelection selection;
    selection.transaction.network = selected.params().network;
    for (const auto& coin : chosen.coins) {
        selection.transaction.inputs.push_back({coin.point, 0xffffffffU, {}, {}});
        selection.coins.push_back(coin.coin);
    }
    selection.transaction.outputs.push_back({amount, ML_DSA_65, recipient});
    if (chosen.terms.change != 0)
        selection.transaction.outputs.push_back({chosen.terms.change, ML_DSA_65, change_owner});
    auto request = prepare_selected_payment(std::move(selection), PaymentRequestMode::multi_owner, budget);
    const auto reviewed = inspect_economical_payment(request, policy, selected.params().network);
    if (reviewed.terms.fee != chosen.terms.fee || reviewed.terms.change != chosen.terms.change)
        throw Error("prepared payment differs from selected economical terms");
    deadline();
    return request;
}

PaymentRequest Node::pending_payment_request(const Hash& id, const PaymentPreparationLimits& budget) const {
    chainstate_.require_usable();
    const auto found = std::ranges::find(pending_.scores, id, &PendingScore::id);
    if (found == pending_.scores.end() || expired(found->admitted_at, clock_()))
        throw Error("fee bump requires an unexpired pending payment");
    const auto& pending = pending_.transactions[static_cast<std::size_t>(found - pending_.scores.begin())];
    if (pending.outputs.size() != 2 || pending.outputs[0].owner == pending.outputs[1].owner)
        throw Error("fee bump requires a distinct change output");
    if (pending.inputs.size() > budget.coin_rows)
        throw Error("payment preparation coin lookup budget exceeded");

    check_preparation_deadline(budget);
    PaymentSelection selection{unsigned_base(pending), {}};
    selection.coins.reserve(pending.inputs.size());
    chainstate_.with_coin_view(chain_, [&](const CoinView& view) {
        for (const auto& input : pending.inputs) {
            check_preparation_deadline(budget);
            const auto coin = view.coin(input.previous);
            if (!coin) throw CoinViewError("pending input missing from the selected coin view");
            selection.coins.push_back(*coin);
        }
    });
    return prepare_selected_payment(std::move(selection), PaymentRequestMode::multi_owner, budget);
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
            if (!parents.emplace(id, unsigned_base(tx)).second)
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
