// Copyright (c) 2026 The CupidCoin developers. Distributed under the MIT license.
#include "cupid/chain.hpp"
#include "branch_state.hpp"
#include "chain_metadata_index.hpp"
#if defined(CUPID_STARTUP_TIMING) && CUPID_STARTUP_TIMING
#include "startup_timing.hpp"
#endif
#include "chain_paths.hpp"
#include "persistent_undo.hpp"
#include "reorg_state.hpp"
#include <algorithm>
#include <limits>
#include <optional>
#include <type_traits>

namespace cupid {
namespace {
static_assert(std::is_nothrow_move_assignable_v<detail::MetadataLeasePtr>);
static_assert(noexcept(std::declval<detail::ChainMetadataIndex::Preparation&>().publish(
    std::declval<const detail::MetadataLeasePtr&>())));

void remove_coins(Ledger& ledger, const Utxos& coins) {
    for (const auto& [point, expected] : coins) {
        const auto current = ledger.coins.find(point);
        if (current == ledger.coins.end() || current->second != expected)
            throw Error("inconsistent chain ledger delta");
        ledger.coins.erase(current);
    }
}

void restore_coins(Ledger& ledger, const Utxos& coins) {
    for (const auto& coin : coins) {
        if (!ledger.coins.insert(coin).second) throw Error("chain ledger delta would overwrite a coin");
    }
}

void connect(Ledger& ledger, const LedgerDelta& delta) {
    remove_coins(ledger, delta.spent);
    restore_coins(ledger, delta.created);
    for (const auto& id : delta.transaction_ids)
        if (!ledger.transaction_ids.insert(id).second) throw Error("duplicate connected transaction identifier");
}

/** Borrow the selected ledger, optionally applying a delta already validated
 * against it. The ledger and delta stay unchanged throughout the callback.
 */
class SelectedCoinView final : public CoinView {
public:
    SelectedCoinView(const CoinView& base, const LedgerDelta* delta, SelectedStateCounts counts) noexcept
        : base_(base), delta_(delta), counts_(counts) {}
    std::optional<Coin> coin(const OutPoint& point) const override {
        if (delta_) {
            const auto created = delta_->created.find(point);
            if (created != delta_->created.end()) return created->second;
            if (delta_->spent.contains(point)) return std::nullopt;
        }
        return base_.coin(point);
    }
    bool contains_transaction(const Hash& id) const override {
        return (delta_ && delta_->transaction_ids.contains(id)) || base_.contains_transaction(id);
    }
    bool empty() const override {
        return counts_.coins == 0 && counts_.transaction_ids == 0;
    }
private:
    const CoinView& base_;
    const LedgerDelta* delta_;
    SelectedStateCounts counts_;
};

SelectedStateCounts updated_counts(SelectedStateCounts counts, const LedgerDelta& delta) {
    if (counts.coins < delta.spent.size()) throw Error("selected coin count underflow");
    counts.coins -= delta.spent.size();
    if (delta.created.size() > std::numeric_limits<std::size_t>::max() - counts.coins ||
        delta.transaction_ids.size() > std::numeric_limits<std::size_t>::max() - counts.transaction_ids)
        throw Error("selected state count overflow");
    counts.coins += delta.created.size();
    counts.transaction_ids += delta.transaction_ids.size();
    return counts;
}

/** The authenticated parent is independent of the legacy selected-state
 * reconstruction. Retain that comparison when the selected state will change.
 */
class ComparedParent final : public CoinView {
public:
    ComparedParent(const CoinView& primary, const CoinView& independent, bool& disagreement) noexcept
        : primary_(primary), independent_(independent), disagreement_(disagreement) {}
    std::optional<Coin> coin(const OutPoint& point) const override {
        const auto value = primary_.coin(point);
        if (value != independent_.coin(point)) reject();
        return value;
    }
    bool contains_transaction(const Hash& id) const override {
        const auto value = primary_.contains_transaction(id);
        if (value != independent_.contains_transaction(id)) reject();
        return value;
    }
    bool empty() const override {
        const auto value = primary_.empty();
        if (value != independent_.empty()) reject();
        return value;
    }
private:
    [[noreturn]] void reject() const {
        disagreement_ = true;
        throw CoinViewError("authenticated parent differs from independently reconstructed state; reopen the node");
    }
    const CoinView& primary_;
    const CoinView& independent_;
    bool& disagreement_;
};

/** Publish a delta validated against this unchanged ledger. The additions are
 * separately allocated copies so the retained undo delta keeps its own nodes.
 * These containers share the default allocator and nonthrowing key comparisons;
 * erasure and node transfer need no allocations after persistence succeeds.
 */
void publish_delta(Ledger& ledger, const LedgerDelta& delta, Ledger& additions) noexcept {
    for (const auto& [point, coin] : delta.spent) {
        (void)coin;
        ledger.coins.erase(point);
    }
    ledger.coins.merge(additions.coins);
    ledger.transaction_ids.merge(additions.transaction_ids);
}

bool charge(std::size_t& remaining, std::size_t amount) noexcept {
    if (amount > remaining) return false;
    remaining -= amount;
    return true;
}

template<class ReadHeader>
std::optional<std::vector<BlockHeader>> validation_headers(const ConsensusParams& params,
        const Hash& tip, std::size_t& remaining, ReadHeader read) {
    const auto& last = read(tip);
    std::uint64_t count = MEDIAN_TIME_WINDOW;
    if (params.uses_interval_retarget() && params.retarget_interval >= 2 &&
        last.height != std::numeric_limits<std::uint64_t>::max() &&
        (last.height + 1) % params.retarget_interval == 0) {
        count = std::max(count, params.retarget_interval);
    }
    std::vector<BlockHeader> result;
    auto current = tip;
    while (count-- != 0) {
        if (!charge(remaining, 1)) return std::nullopt;
        const auto& header = read(current);
        result.push_back(header);
        if (header.height == 0) break;
        current = header.previous;
    }
    std::reverse(result.begin(), result.end());
    return result;
}

std::size_t undo_items(const LedgerDelta& delta) noexcept {
    return delta.spent.size() + delta.created.size() + delta.transaction_ids.size();
}
} // namespace

BlockBodyUnavailable::BlockBodyUnavailable(const Hash& block, std::vector<Hash> recovery)
    : Error("block body is explicitly omitted: " + hex(block)), id(block), recovery(std::move(recovery)) {}

BranchStateUnavailable::BranchStateUnavailable(const Hash& block)
    : CoinViewError("branch state is explicitly omitted: " + hex(block)), id(block) {}

ChainEntry::ChainEntry(BlockHeader header_value, const Hash& body, const Work& cumulative,
                       LedgerDelta delta)
    : header(header_value), body_hash(body), work(cumulative),
      undo_items_(cupid::undo_items(delta)),
      resident_(std::make_shared<const LedgerDelta>(std::move(delta))) {}

ChainEntry::ChainEntry(BlockHeader header_value, const Hash& body, const Work& cumulative,
                       const Hash& undo_hash, std::size_t items)
    : header(header_value), body_hash(body), work(cumulative), undo_hash_(undo_hash), undo_items_(items) {}

const LedgerDelta& ChainEntry::resident_delta() const {
    if (!resident_) throw Error("historical undo must be acquired through Chain::delta");
    return *resident_;
}

Chain::Chain(ConsensusParams params) : params_(params) {
    const auto genesis = genesis_block(params_);
    tip_ = block_id(genesis.header);
    genesis_ = tip_;
    entries_.emplace(tip_, ChainEntry{genesis.header, block_body_checksum(encode_block(genesis)),
                                     block_work(genesis.header.bits), LedgerDelta{}});
    active_.push_back(tip_);
}

std::optional<ChainEntry> Chain::find_entry(const Hash& id) const {
    if (metadata_index_) metadata_index_->require_usable();
    const auto resident = entries_.find(id);
    if (resident != entries_.end()) return resident->second;
    if (metadata_index_) {
        const auto record = metadata_ ? metadata_index_->find(metadata_, id) :
                                       metadata_index_->find_private(metadata_build_.entries, id);
        if (record)
            return ChainEntry{record->header, record->body_hash, record->work, record->undo_hash, record->undo_items};
    }
    return std::nullopt;
}
const detail::MetadataSnapshot& Chain::metadata_snapshot() const {
    if (metadata_) return metadata_->snapshot();
    if (metadata_index_) metadata_index_->require_private_builder();
    return metadata_build_;
}
bool Chain::contains(const Hash& id) const {
    return metadata_index_ ? find_entry(id).has_value() : entries_.contains(id);
}
ChainEntry Chain::entry(const Hash& id) const {
    if (auto record = find_entry(id)) return std::move(*record);
    throw std::out_of_range("unknown block index entry");
}
void Chain::require_current_metadata() const {
    if (metadata_index_) {
        metadata_index_->require_lease(metadata_);
        if (metadata_->snapshot() != metadata_index_->published())
            throw CoinViewError("cannot update a superseded chain metadata snapshot");
    }
}
namespace {
AnchoredIndexRecord indexed_record(const Hash& id, const ChainEntry& entry) {
    const auto undo = entry.undo_hash();
    if (!undo) throw CoinViewError("indexed entry lacks an undo commitment");
    return {id, entry.header, entry.body_hash, entry.work, *undo, entry.undo_items()};
}
} // namespace
void Chain::append_restored(const Hash& id, ChainEntry entry) {
    if (metadata_index_) {
#if defined(CUPID_STARTUP_TIMING) && CUPID_STARTUP_TIMING
        startup_timing::PhaseScope timing(startup_timing::Phase::metadata_records);
#endif
        metadata_index_->require_private_builder();
        if (metadata_build_.arrival_count == std::numeric_limits<std::size_t>::max())
            throw Error("arrival index capacity exhausted");
        metadata_build_.entries = metadata_index_->insert(metadata_build_.entries, indexed_record(id, entry), true);
        metadata_build_.arrivals = metadata_index_->insert_ordered(metadata_build_.arrivals,
            detail::OrderedMetadata::arrival, metadata_build_.arrival_count, id, true);
        ++metadata_build_.arrival_count;
        // The workspace is private until reconstruction succeeds. Bound
        // scratch transaction duration and rollback-journal work by committing
        // chunks without publishing an intermediate root.
        if (metadata_build_.arrival_count % detail::METADATA_INDEX_BUILD_BATCH == 0) {
            metadata_index_->commit();
            metadata_index_->begin();
        }
    } else {
        entries_.emplace(id, std::move(entry));
        arrival_order_.push_back(id);
    }
}

std::size_t Chain::arrival_count() const {
    if (!metadata_index_) return arrival_order_.size();
    metadata_index_->require_usable();
    return metadata_snapshot().arrival_count;
}
Hash Chain::arrival_id(std::size_t ordinal) const {
    if (ordinal >= arrival_count()) throw Error("ordinal is outside the arrival sequence");
    if (!metadata_index_) return arrival_order_[ordinal];
    return metadata_ ? metadata_index_->ordered(metadata_, detail::OrderedMetadata::arrival, ordinal) :
        metadata_index_->ordered_private(metadata_build_.arrivals, detail::OrderedMetadata::arrival, ordinal);
}
void Chain::visit_arrivals(const std::function<void(const Hash&)>& visit) const {
    if (!metadata_index_) {
        for (const auto& id : arrival_order_) visit(id);
        return;
    }
    const auto pinned = metadata_;
    const auto snapshot = metadata_snapshot();
    if (!pinned) {
        for (std::size_t ordinal = 0; ordinal < snapshot.arrival_count; ++ordinal)
            visit(metadata_index_->ordered_private(snapshot.arrivals, detail::OrderedMetadata::arrival, ordinal));
        return;
    }
    std::size_t ordinal = 0;
    metadata_index_->visit_ordered(pinned, detail::OrderedMetadata::arrival,
        [&](std::uint64_t position, const Hash& id) {
            if (ordinal >= snapshot.arrival_count || position != ordinal) {
                metadata_index_->invalidate();
                throw CoinViewError("authenticated arrival sequence is not contiguous");
            }
            ++ordinal;
            visit(id);
        });
    if (ordinal != snapshot.arrival_count) {
        metadata_index_->invalidate();
        throw CoinViewError("authenticated arrival sequence is incomplete");
    }
}
bool Chain::same_arrivals(const Chain& other) const {
    const auto count = arrival_count();
    if (count != other.arrival_count()) return false;
    for (std::size_t ordinal = 0; ordinal < count; ++ordinal)
        if (arrival_id(ordinal) != other.arrival_id(ordinal)) return false;
    return true;
}

std::shared_ptr<const LedgerDelta> Chain::delta(const Hash& id) const {
    const auto& record = entry(id);
    if (record.resident_) return record.resident_;
    const auto undo = undo_source_.lock();
    if (!undo || !record.undo_hash_)
        throw CoinViewError("persistent undo store is closed; reopen the node");
    const auto result = undo->read(*this, id, record.work, *record.undo_hash_);
    if (undo_items(*result) != record.undo_items_)
        throw CoinViewError("persistent undo item count differs from the loaded chain index");
    return result;
}

void Chain::adopt_persistent_undo(const std::shared_ptr<const detail::UndoSource>& undo) {
    if (!undo || persistent_undo_) throw Error("invalid persistent undo adoption");
    // All potentially throwing work precedes release of the resident values.
    for (const auto& id : arrival_order_) {
        auto& record = entries_.at(id);
        record.undo_hash_ = detail::undo_commitment(id, record.work, record.resident_delta());
    }
    undo_source_ = undo;
    persistent_undo_ = true;
    for (const auto& id : arrival_order_) entries_.at(id).resident_.reset();
}

ChainEntry Chain::prepare_entry(const Hash& id, const BlockHeader& header_value,
                                const Hash& body, const Work& work_value, LedgerDelta value) const {
    ChainEntry prepared{header_value, body, work_value, std::move(value)};
    if (persistent_undo_) {
        if (undo_source_.expired()) throw CoinViewError("persistent undo store is closed; reopen the node");
        prepared.undo_hash_ = detail::undo_commitment(id, work_value, prepared.resident_delta());
    }
    return prepared;
}

Hash Chain::active_id(std::uint64_t height) const {
    if (metadata_index_) {
        metadata_index_->require_usable();
        if (height > metadata_snapshot().active_height) throw Error("height is outside the active chain");
        return metadata_ ? metadata_index_->ordered(metadata_, detail::OrderedMetadata::active, height) :
            metadata_index_->ordered_private(metadata_build_.active, detail::OrderedMetadata::active, height);
    }
    if (height >= active_.size()) throw Error("height is outside the active chain");
    return active_[static_cast<std::size_t>(height)];
}

bool Chain::is_active(const Hash& id) const {
    const auto record = find_entry(id);
    if (!record) return false;
    const auto height = record->header.height;
    if (metadata_index_) return height <= metadata_snapshot().active_height && active_id(height) == id;
    return height < active_.size() && active_[static_cast<std::size_t>(height)] == id;
}

std::vector<Hash> Chain::path(const Hash& tip) const {
    std::vector<Hash> result;
    auto current = tip;
    for (;;) {
        const auto record = find_entry(current);
        if (!record) throw Error("unknown block ancestry");
        result.push_back(current);
        if (record->header.height == 0) break;
        current = record->header.previous;
        if (result.size() > arrival_count()) throw Error("cyclic block ancestry");
    }
    std::reverse(result.begin(), result.end());
    return result;
}

std::vector<BlockHeader> Chain::ancestry(const Hash& tip) const {
    std::vector<BlockHeader> result;
    for (const auto& id : path(tip)) result.push_back(header(id));
    return result;
}

std::vector<BlockHeader> Chain::validation_ancestry(const Hash& tip) const {
    auto remaining = std::numeric_limits<std::size_t>::max();
    return validation_headers(params_, tip, remaining,
        [this](const Hash& id) { return header(id); }).value();
}

std::optional<Chain::BranchPaths> Chain::branch_paths(const Hash& from, const Hash& to,
                                                      std::size_t& remaining) const {
    BranchPaths result;
    auto left = from;
    auto right = to;
    while (left != right) {
        const auto a = header(left);
        const auto b = header(right);
        if (a.height >= b.height) {
            if (!charge(remaining, 1)) return std::nullopt;
            result.disconnect.push_back(left);
            left = a.previous;
        }
        if (b.height >= a.height) {
            if (!charge(remaining, 1)) return std::nullopt;
            result.connect.push_back(right);
            right = b.previous;
        }
    }
    std::reverse(result.connect.begin(), result.connect.end());
    return result;
}

Chain::IndexedPaths Chain::prepare_indexed_paths(const Hash& parent) {
    require_current_metadata();
    IndexedPaths result;
    result.previous = metadata_;
    auto parent_snapshot = metadata_snapshot();
    const auto previous = parent_snapshot;
    auto left = tip_;
    auto right = parent;
    auto left_header = header(left);
    auto right_header = header(right);
    result.parent_height = right_header.height;
    if (left_header.height != previous.active_height)
        throw CoinViewError("selected metadata height differs from its tip");
    const auto retreat = [this](Hash& id, BlockHeader& current) {
        if (current.height == 0) throw CoinViewError("branch ancestry does not share genesis");
        const auto previous = current.previous;
        const auto preceding = header(previous);
        if (preceding.height != current.height - 1)
            throw CoinViewError("branch ancestry height is inconsistent");
        id = previous;
        current = preceding;
    };
    while (left != right) {
        const auto left_height = left_header.height;
        const auto right_height = right_header.height;
        if (left_height >= right_height) retreat(left, left_header);
        if (right_height >= left_height) retreat(right, right_header);
    }
    result.common_height = left_header.height;
    if (metadata_index_->ordered(result.previous, detail::OrderedMetadata::active,
                                 result.common_height) != left)
        throw CoinViewError("common ancestor differs from the captured active index");

    // Commit the unpublished parent path before any later callback can fail.
    // Its nodes remain available to this attempt and older Chain snapshots.
    metadata_index_->begin();
    try {
        auto current = tip_;
        for (auto height = previous.active_height; height > result.common_height; --height) {
            const auto record = header(current);
            if (record.height != height ||
                metadata_index_->ordered(result.previous, detail::OrderedMetadata::active, height) != current)
                throw CoinViewError("disconnected path differs from the captured active index");
            parent_snapshot.active = metadata_index_->erase_ordered(parent_snapshot.active,
                detail::OrderedMetadata::active, height, current);
            current = record.previous;
        }
        if (current != left) throw CoinViewError("disconnected path missed its common ancestor");
        current = parent;
        for (auto height = result.parent_height; height > result.common_height; --height) {
            const auto record = header(current);
            if (record.height != height) throw CoinViewError("connected path height is inconsistent");
            parent_snapshot.active = metadata_index_->insert_ordered(parent_snapshot.active,
                detail::OrderedMetadata::active, height, current);
            current = record.previous;
        }
        if (current != left) throw CoinViewError("connected path missed its common ancestor");
        metadata_index_->commit();
    } catch (...) {
        metadata_index_->invalidate();
        throw;
    }
    parent_snapshot.active_height = result.parent_height;
    result.parent = metadata_index_->pin(parent_snapshot, genesis_);
    return result;
}

ChainChange Chain::add(const Block& b, std::uint64_t now,
                       const std::function<void(const Block&)>& persist) {
    return add_persistent(b, now, [&](const ChainUpdate&) {
        if (persist) persist(b);
    });
}

ChainChange Chain::add_persistent(const Block& b, std::uint64_t now,
                                  const std::function<void(const ChainUpdate&)>& persist) {
    return add_impl(b, now, persist, nullptr);
}

ChainChange Chain::add_from_selected(const Block& b, std::uint64_t now,
                                     const Hash& expected_tip, const CoinView& selected,
                                     const std::function<void(const ChainUpdate&)>& persist,
                                     const CoinView* authenticated_parent, bool* disagreement,
                                     const CoinView* immutable_selected,
                                     const Hash* authenticated_parent_root,
                                     const std::function<detail::ReorgState&()>& prepare_reorg,
                                     const MissingForkBodies& missing_fork_bodies) {
    if (expected_tip != tip_) throw CoinViewError("persistent parent does not match the selected tip");
    if (!persist) throw Error("persistent parent validation requires a persistence callback");
    if (authenticated_parent && !disagreement)
        throw Error("authenticated parent requires a disagreement guard");
    if (disk_selected_ && (!authenticated_parent || !immutable_selected))
        throw Error("disk-selected acceptance requires authenticated parent and selected roots");
    return add_impl(b, now, persist, &selected, authenticated_parent, disagreement, immutable_selected,
                    authenticated_parent_root, prepare_reorg, missing_fork_bodies);
}

void Chain::reserve_arrivals(std::size_t count) {
    if (metadata_index_) {
        if (count > std::numeric_limits<std::size_t>::max() - metadata_snapshot().arrival_count)
            throw Error("arrival index capacity exhausted");
        return;
    }
    const auto size = arrival_order_.size();
    const auto limit = arrival_order_.max_size();
    if (count > limit - size) throw Error("block index capacity exhausted");
    if (size + count <= arrival_order_.capacity()) return;
    const auto capacity = arrival_order_.capacity();
    const auto grown = capacity > limit / 2 ? limit : std::max<std::size_t>(1, capacity * 2);
    arrival_order_.reserve(std::max(size + count, grown));
}

std::size_t Chain::add_losing_batch_from_selected(std::span<const Block> blocks, std::uint64_t now,
    const Hash& expected_tip, const CoinView& selected,
    const std::function<void(const StagedForkEntries&, std::span<const StagedForkBody>,
                             const detail::BranchState&)>& persist,
    const CoinView* authenticated_parent) {
    if (expected_tip != tip_) throw CoinViewError("persistent parent does not match the selected tip");
    if (!persist) throw Error("persistent batch validation requires a persistence callback");
    require_current_metadata();
    std::optional<detail::ChainMetadataIndex::Preparation> metadata_preparation;
    if (metadata_index_) metadata_preparation.emplace(metadata_index_->prepare());
    if (blocks.size() < 2 || blocks.size() > MAX_STAGED_FORK_BLOCKS) return 0;
    auto previous = blocks.front().header.previous;
    if (previous == tip_ || !contains(previous)) return 0;

    std::size_t remaining = MAX_STAGED_FORK_ITEMS;
    std::size_t bytes_left = MAX_STAGED_FORK_BYTES;
    StagedForkEntries staged;
    std::vector<StagedForkBody> bodies;
    bodies.reserve(blocks.size());
    const auto entry_for = [&](const Hash& id) -> ChainEntry {
        const auto found = staged.find(id);
        return found == staged.end() ? entry(id) : found->second;
    };
    std::optional<detail::BranchState> branch;
    if (authenticated_parent) branch.emplace(*authenticated_parent);
    else branch.emplace(ledger_, selected);
    auto& overlay = *branch;
    for (const auto& block : blocks) {
        const auto id = block_id(block.header);
        if (block.header.previous != previous || contains(id) || staged.contains(id))
            return 0;
        const auto headers = validation_headers(params_, previous, remaining,
            [&](const Hash& key) { return entry_for(key).header; });
        if (!headers) return 0;
        validate_header(block.header, *headers, params_, now);
        const auto work = add_work(entry_for(previous).work, block_work(block.header.bits));
        // Selection and mempool preparation for a winner remain on the
        // ordinary single-block path, including its complete reconstruction.
        if (work > this->work()) return 0;

        // These counts bound the candidate's possible net delta before
        // validation allocates it, and also charge ephemeral inputs/outputs.
        if (!charge(remaining, block.transactions.size())) return 0;
        for (const auto& tx : block.transactions)
            if (!charge(remaining, tx.inputs.size()) || !charge(remaining, tx.outputs.size()))
                return 0;
        auto body = encode_block(block);
        if (!charge(bytes_left, body.size())) return 0;

        if (staged.empty() && !authenticated_parent) {
            const auto paths = branch_paths(tip_, previous, remaining);
            if (!paths) return 0;
            // Counts were obtained from validated canonical deltas. Charge
            // the entire prefix before materializing any touched keys.
            for (const auto& key : paths->disconnect)
                if (!charge(remaining, entry(key).undo_items())) return 0;
            for (const auto& key : paths->connect)
                if (!charge(remaining, entry(key).undo_items())) return 0;
            for (const auto& key : paths->disconnect) overlay.disconnect(*delta(key));
            for (const auto& key : paths->connect) overlay.connect(*delta(key));
        }
        auto delta = validate_block_delta(block, *headers, overlay, params_, now);
        overlay.connect(delta);
        const auto body_hash = block_body_checksum(body);
        staged.emplace(id, prepare_entry(id, block.header, body_hash, work, std::move(delta)));
        bodies.push_back({id, std::move(body)});
        previous = id;
    }

    // Publication has no allocation boundary after the durable callback.
    // Resident map nodes and arrival capacity, or the indexed snapshot, are ready.
    reserve_arrivals(bodies.size());
    auto prepared_metadata = metadata_snapshot();
    detail::MetadataLeasePtr prepared_lease;
    if (metadata_index_) {
        std::array<AnchoredIndexRecord, MAX_STAGED_FORK_BLOCKS> records{};
        for (std::size_t i = 0; i < bodies.size(); ++i)
            records[i] = indexed_record(bodies[i].id, staged.at(bodies[i].id));
        metadata_index_->begin();
        try {
            for (std::size_t i = 0; i < bodies.size(); ++i) {
                prepared_metadata.entries = metadata_index_->insert(prepared_metadata.entries, records[i]);
                prepared_metadata.arrivals = metadata_index_->insert_ordered(prepared_metadata.arrivals,
                    detail::OrderedMetadata::arrival, prepared_metadata.arrival_count, records[i].id);
                ++prepared_metadata.arrival_count;
            }
            metadata_index_->commit();
        } catch (...) {
            metadata_index_->invalidate();
            throw;
        }
        prepared_lease = metadata_index_->pin(prepared_metadata, genesis_);
    }
    persist(staged, bodies, overlay);
    if (persistent_undo_)
        for (auto& [id, entry] : staged) {
            (void)id;
            entry.resident_.reset();
        }
    if (metadata_index_) {
        metadata_ = std::move(prepared_lease);
        metadata_preparation->publish(metadata_);
    } else {
        entries_.merge(staged);
        for (const auto& record : bodies) arrival_order_.push_back(record.id);
    }
    return bodies.size();
}

ChainChange Chain::add_impl(const Block& b, std::uint64_t now,
                            const std::function<void(const ChainUpdate&)>& persist,
                            const CoinView* selected_base, const CoinView* authenticated_parent,
                            bool* disagreement, const CoinView* immutable_selected,
                            const Hash* authenticated_parent_root,
                            const std::function<detail::ReorgState&()>& prepare_reorg,
                            const MissingForkBodies& missing_fork_bodies) {
    const auto id = block_id(b.header);
    require_current_metadata();
    std::optional<detail::ChainMetadataIndex::Preparation> metadata_preparation;
    if (metadata_index_) metadata_preparation.emplace(metadata_index_->prepare());
    if (const auto known = find_entry(id)) {
        if (known->body_hash != block_body_checksum(encode_block(b)))
            throw Error("known block header has a different body");
        return {};
    }
    if (persistent_undo_ && !selected_base)
        throw Error("persistent chain requires store-owned block acceptance");
    const auto parent = find_entry(b.header.previous);
    if (!parent) throw Error("unknown parent block");
    const auto headers = validation_ancestry(b.header.previous);
    // Reject invalid candidate headers before reconstructing side-chain state.
    validate_header(b.header, headers, params_, now);
    const auto work = add_work(parent->work, block_work(b.header.bits));
    ChainChange change;
    change.added = true;
    change.tip_changed = work > this->work();
    const bool extends_tip = b.header.previous == tip_;
    const bool indexed_reorg = disk_selected_ && metadata_index_ && change.tip_changed && !extends_tip;
    if (indexed_reorg && (!authenticated_parent || !authenticated_parent_root || !prepare_reorg || !disagreement))
        throw CoinViewError("indexed reorganization requires an authenticated parent and scratch state");
    // A losing persistent import needs only its authenticated parent. The
    // selected tables and resident ledger do not change. Reconstruct the paths
    // on a winner (and in the standalone/reference implementation).
    BranchPaths paths;
    const bool reconstruct = !indexed_reorg && (!authenticated_parent || change.tip_changed);
    if (reconstruct) {
        auto remaining = std::numeric_limits<std::size_t>::max();
        paths = branch_paths(tip_, b.header.previous, remaining).value();
    }
    const detail::SpanBlockPath resident_disconnect(paths.disconnect), resident_connect(paths.connect);
    const auto require_fork_bodies = [&](const BlockPath& disconnect, const BlockPath& connect) {
        if (!missing_fork_bodies) return;
        auto missing = missing_fork_bodies(disconnect, connect);
        if (missing.empty()) return;
        // The indexed path checked the candidate before preparing its paths.
        // On the resident path, validate it on the authenticated parent before
        // allowing it to trigger a series of historical downloads.
        if (!indexed_reorg)
            (void)validate_block_delta(b, headers, *authenticated_parent, params_, now);
        const auto first = missing.front();
        throw BlockBodyUnavailable(first, std::move(missing));
    };
    const auto connecting_delta = [&](const BlockPath& path, std::uint64_t i) {
        try {
            return delta(path.at(i));
        } catch (BranchStateUnavailable& missing) {
            // Each connected block may need the tree of its parent to replay undo.
            const auto following = std::min<std::uint64_t>(path.size() - i - 1,
                                                           detail::MAX_BRANCH_REPLAY_BLOCKS - 1);
            if (following != 0) missing.replay_through = header(path.at(i + following)).previous;
            throw;
        }
    };
    const LedgerCoinView resident_parent(ledger_);
    std::optional<detail::BranchState> fork_state;
    std::optional<ComparedParent> compared;
    const CoinView* parent_view = selected_base ? selected_base : &resident_parent;
    if (!extends_tip && reconstruct) {
        if (change.tip_changed && authenticated_parent)
            require_fork_bodies(resident_disconnect, resident_connect);
        if (disk_selected_) fork_state.emplace(*parent_view, disk_counts_.coins, disk_counts_.transaction_ids);
        else fork_state.emplace(ledger_, *parent_view);
        for (const auto& old : paths.disconnect) fork_state->disconnect(*delta(old));
        for (std::uint64_t i = 0; i < resident_connect.size(); ++i)
            fork_state->connect(*connecting_delta(resident_connect, i));
        parent_view = &*fork_state;
    }
    if (authenticated_parent) {
        if (reconstruct) {
            compared.emplace(*authenticated_parent, *parent_view, *disagreement);
            parent_view = &*compared;
        } else parent_view = authenticated_parent;
    }
    auto delta = validate_block_delta(b, headers, *parent_view, params_, now);
    std::optional<IndexedPaths> indexed_paths;
    std::optional<detail::IndexedBlockPath> indexed_disconnect, indexed_connect;
    if (indexed_reorg) {
        // Invalid candidate bodies cannot leave a whole speculative suffix.
        // Full root equality below checks this independently reconstructed parent.
        indexed_paths.emplace(prepare_indexed_paths(b.header.previous));
        const auto& plan = *indexed_paths;
        const auto disconnected = plan.previous->snapshot().active_height - plan.common_height;
        const auto connected = plan.parent_height - plan.common_height;
        indexed_disconnect.emplace(*metadata_index_, plan.previous,
            plan.previous->snapshot().active_height, disconnected, true);
        indexed_connect.emplace(*metadata_index_, plan.parent,
            connected == 0 ? 0 : plan.common_height + 1, connected, false);
    }
    const BlockPath& disconnect = indexed_disconnect ? static_cast<const BlockPath&>(*indexed_disconnect) :
                                                      resident_disconnect;
    const BlockPath& connect = indexed_connect ? static_cast<const BlockPath&>(*indexed_connect) : resident_connect;
    Ledger additions;
    auto prospective_counts = selected_counts();
    detail::ReorgState* reorg = nullptr;
    if (change.tip_changed) {
        if (indexed_reorg) {
            require_fork_bodies(disconnect, connect);
            reorg = &prepare_reorg();
            if (reorg->counts() != prospective_counts) {
                *disagreement = true;
                throw CoinViewError("scratch reorganization counts differ from the selected state");
            }
            for (std::uint64_t i = 0; i < disconnect.size(); ++i)
                reorg->disconnect(*this->delta(disconnect.at(i)));
            for (std::uint64_t i = 0; i < connect.size(); ++i)
                reorg->connect(*connecting_delta(connect, i));
            if (reorg->root() != *authenticated_parent_root) {
                *disagreement = true;
                throw CoinViewError("authenticated parent differs from independently reconstructed state; reopen the node");
            }
            reorg->connect(delta);
            prospective_counts = reorg->counts();
            const auto prospective_root = reorg->root();
            if (is_zero(prospective_root) !=
                (prospective_counts.coins == 0 && prospective_counts.transaction_ids == 0)) {
                *disagreement = true;
                throw CoinViewError("scratch reorganization root and counts disagree");
            }
            reorg->seal();
        } else if (fork_state) {
            fork_state->connect(delta);
            if (disk_selected_) fork_state->prepare_disk_view(*immutable_selected);
            else fork_state->prepare_publication();
            prospective_counts = {fork_state->coin_count(), fork_state->history_count()};
        } else {
            prospective_counts = updated_counts(prospective_counts, delta);
            if (!disk_selected_) {
                additions.coins = delta.created;
                additions.transaction_ids = delta.transaction_ids;
            }
        }
    }
    // Allocate before the durability boundary. Moving a prepared map node and
    // appending an array to reserved capacity cannot fail from allocation.
    const auto body = encode_block(b);
    const auto body_hash = block_body_checksum(body);
    std::map<Hash, ChainEntry> prepared;
    prepared.emplace(id, prepare_entry(id, b.header, body_hash, work, std::move(delta)));
    auto entry = prepared.extract(id);
    reserve_arrivals(1);
    std::size_t active_size = 0;
    std::size_t shared_size = 0;
    if (change.tip_changed) {
        const auto old_height = metadata_index_ ? metadata_snapshot().active_height : tip_header().height;
        if (disconnect.size() > old_height)
            throw Error("active-chain reorganization would disconnect genesis");
        const auto shared_height = old_height - disconnect.size();
        if (shared_height >= b.header.height || connect.size() != b.header.height - shared_height - 1)
            throw Error("active-chain reorganization length is inconsistent");
        if (!metadata_index_) {
            const auto limit = active_.max_size();
            if (b.header.height >= limit) throw Error("active-chain index capacity exhausted");
            active_size = static_cast<std::size_t>(b.header.height) + 1;
            shared_size = static_cast<std::size_t>(shared_height) + 1;
            if (active_size > active_.capacity()) {
                const auto capacity = active_.capacity();
                const auto grown = capacity > limit / 2 ? limit : capacity * 2;
                active_.reserve(std::max(active_size, grown));
            }
        }
    }
    // Prepare immutable metadata before the main commit. A failed callback
    // leaves the old root visible and unpublished nodes retained for retry.
    auto prepared_metadata = metadata_snapshot();
    detail::MetadataLeasePtr prepared_lease;
    if (metadata_index_) {
        require_current_metadata();
        if (indexed_paths) {
            if (metadata_snapshot() != indexed_paths->previous->snapshot())
                throw CoinViewError("metadata snapshot changed during reorganization preparation");
            prepared_metadata.active = indexed_paths->parent->snapshot().active;
        }
        const auto record = indexed_record(id, entry.mapped());
        metadata_index_->begin();
        try {
            prepared_metadata.entries = metadata_index_->insert(prepared_metadata.entries, record);
            prepared_metadata.arrivals = metadata_index_->insert_ordered(prepared_metadata.arrivals,
                detail::OrderedMetadata::arrival, prepared_metadata.arrival_count, id);
            ++prepared_metadata.arrival_count;
            if (change.tip_changed) {
                if (!indexed_paths) {
                    auto height = metadata_snapshot().active_height;
                    for (const auto& old : paths.disconnect) {
                        if (height == 0 || header(old).height != height)
                            throw CoinViewError("disconnected active metadata height is inconsistent");
                        prepared_metadata.active = metadata_index_->erase_ordered(prepared_metadata.active,
                            detail::OrderedMetadata::active, height, old);
                        --height;
                    }
                    for (const auto& next : paths.connect) {
                        ++height;
                        if (header(next).height != height)
                            throw CoinViewError("connected active metadata height is inconsistent");
                        prepared_metadata.active = metadata_index_->insert_ordered(prepared_metadata.active,
                            detail::OrderedMetadata::active, height, next);
                    }
                }
                prepared_metadata.active = metadata_index_->insert_ordered(prepared_metadata.active,
                    detail::OrderedMetadata::active, b.header.height, id);
                prepared_metadata.active_height = b.header.height;
            }
            metadata_index_->commit();
        } catch (...) {
            metadata_index_->invalidate();
            throw;
        }
        prepared_lease = metadata_index_->pin(prepared_metadata, genesis_);
    }
    // Complete all consensus checks before any durable or visible state change.
    if (persist) {
        const auto* selected_delta = change.tip_changed && extends_tip ? &entry.mapped().resident_delta() : nullptr;
        const SelectedCoinView resident_selected(disk_selected_ ? *immutable_selected : resident_parent,
                                                  selected_delta, prospective_counts);
        const CoinView* selected = &resident_selected;
        if (reorg) selected = reorg;
        else if (change.tip_changed && fork_state) selected = &*fork_state;
        const auto selected_height = change.tip_changed ? b.header.height : tip_header().height;
        persist(ChainUpdate{id, entry.mapped(), body, tip_, change.tip_changed,
                            disconnect, connect, *selected, selected_height});
    }
    auto* installed = &entry.mapped();
    if (metadata_index_) {
        metadata_ = std::move(prepared_lease);
        metadata_preparation->publish(metadata_);
    } else {
        installed = &entries_.insert(std::move(entry)).position->second;
        arrival_order_.push_back(id);
    }
    if (change.tip_changed) {
        // Capacity was reserved before persistence. Only the changed suffix is
        // written, and no allocation or throwing element operation remains.
        if (!metadata_index_) {
            active_.resize(active_size);
            std::copy(paths.connect.begin(), paths.connect.end(),
                      active_.begin() + static_cast<std::ptrdiff_t>(shared_size));
            active_.back() = id;
        }
        tip_ = id;
        if (disk_selected_) disk_counts_ = prospective_counts;
        else if (extends_tip) publish_delta(ledger_, installed->resident_delta(), additions);
        else fork_state->publish();
    }
    if (persistent_undo_) installed->resident_.reset();
    return change;
}

void Chain::restore_cached(const CachedBlockSource& source, const Hash& tip, Ledger ledger) {
    auto restored = reconstruct_cached(source, tip);
    if (ledger != restored.ledger_) throw Error("cached UTXO or transaction history is inconsistent");
    *this = std::move(restored);
}

Chain Chain::reconstruct_cached(const CachedBlockSource& source, const Hash& tip,
                                const std::shared_ptr<const detail::UndoSource>& undo,
                                const CachedRecordVerifier& verify,
                                const AnchoredIndexSource& prefix,
                                const std::function<Ledger(const Hash&)>& selected,
                                bool indexed_metadata, const detail::MetadataRestartSource* imported) const {
    Chain restored(params_);
    std::optional<detail::ChainMetadataIndex::Preparation> metadata_builder;
    if ((prefix && !selected) || (selected && (!undo || !verify)))
        throw Error("authenticated index restoration requires verified prefix, suffix and selected state");
    if (imported && (!indexed_metadata || prefix || !selected || !imported->import ||
                     !imported->require_verified_parent || !imported->observe_verified_record ||
                     !imported->finish_verified))
        throw Error("metadata import requires complete independent history validation");
    if (undo) {
        restored.undo_source_ = undo;
        restored.persistent_undo_ = true;
    }
    if (indexed_metadata) {
#if defined(CUPID_STARTUP_TIMING) && CUPID_STARTUP_TIMING
        startup_timing::PhaseScope timing(startup_timing::Phase::metadata_records);
#endif
        if (!undo || !verify) throw Error("indexed metadata requires authenticated restoration");
        restored.metadata_index_ = std::make_shared<detail::ChainMetadataIndex>();
        metadata_builder.emplace(restored.metadata_index_->prepare(true));
        if (imported) {
            imported->import(*restored.metadata_index_);
            restored.metadata_build_ = imported->snapshot;
        } else restored.metadata_index_->begin();
        restored.active_.clear();
    }
    std::size_t validated_arrivals = 0;
    const auto append = [&](const Hash& id, ChainEntry entry) {
        if (!imported) {
            restored.append_restored(id, std::move(entry));
            return;
        }
        if (validated_arrivals >= imported->snapshot.arrival_count ||
            restored.arrival_id(validated_arrivals) != id)
            throw CoinViewError("imported metadata arrival differs from independently validated history");
        const auto expected = indexed_record(id, entry);
        const auto actual = restored.metadata_index_->find_private(imported->snapshot.entries, id);
        if (!actual || detail::metadata_tree::encode_leaf(*actual) != detail::metadata_tree::encode_leaf(expected))
            throw CoinViewError("imported metadata entry differs from independently validated history");
        imported->observe_verified_record(expected);
        ++validated_arrivals;
    };
    // The source must authenticate the entire prefix before returning. This
    // tentative index is not published and cannot be used to validate a suffix
    // until the caller's independent commitment has matched.
    if (prefix) {
#if defined(CUPID_STARTUP_TIMING) && CUPID_STARTUP_TIMING
        startup_timing::PhaseScope timing(startup_timing::Phase::history_verification);
#endif
        prefix([&](const AnchoredIndexRecord& value) {
            const auto& header = value.header;
            if (block_id(header) != value.id || restored.contains(value.id) ||
                !restored.contains(header.previous))
                throw Error("anchored block order or identity is inconsistent");
            const auto headers = restored.validation_ancestry(header.previous);
            validate_header(header, headers, params_, std::max(unix_time(), header.timestamp));
            if (value.work != add_work(restored.entry(header.previous).work, block_work(header.bits)))
                throw Error("anchored cumulative work is inconsistent");
            if (value.work > restored.work()) restored.tip_ = value.id;
            restored.append_restored(value.id, ChainEntry{header, value.body_hash, value.work,
                                                         value.undo_hash, value.undo_items});
        });
    }
    {
#if defined(CUPID_STARTUP_TIMING) && CUPID_STARTUP_TIMING
        startup_timing::PhaseScope timing(startup_timing::Phase::history_verification);
#endif
        source([&](CachedBlock value) {
            const auto& block = value.block;
            const auto id = block_id(block.header);
            if (imported) imported->require_verified_parent(block.header.previous);
            if ((!imported && restored.contains(id)) || !restored.contains(block.header.previous))
                throw Error("cached block order or parent is inconsistent");
            const auto headers = restored.validation_ancestry(block.header.previous);
            validate_header(block.header, headers, params_,
                            std::max(unix_time(), block.header.timestamp));
            if (value.work != add_work(restored.entry(block.header.previous).work,
                                       block_work(block.header.bits)))
                throw Error("cached cumulative work is inconsistent");
            if (block.transactions.empty() || !block.transactions.front().coinbase ||
                block.header.merkle != merkle_root(block.transactions))
                throw Error("cached block commitment is inconsistent");

            std::set<Hash> ids;
            Utxos outputs;
            std::set<OutPoint> inputs;
            for (const auto& tx : block.transactions) {
                const auto txid = transaction_id(tx);
                if (!ids.insert(txid).second) throw Error("cached transaction identifier is duplicated");
                for (const auto& input : tx.inputs)
                    if (!inputs.insert(input.previous).second)
                        throw Error("cached block spends an output twice");
                for (std::size_t index = 0; index < tx.outputs.size(); ++index) {
                    const auto& output = tx.outputs[index];
                    if (output.amount == 0 || output.amount > MAX_MONEY ||
                        output.scheme != ML_DSA_65 || is_zero(output.owner))
                        throw Error("cached output is invalid");
                    outputs.emplace(OutPoint{txid, static_cast<std::uint32_t>(index)},
                                    Coin{output, block.header.height, tx.coinbase});
                }
            }
            for (auto it = inputs.begin(); it != inputs.end();) {
                if (outputs.erase(*it) != 0) it = inputs.erase(it);
                else ++it;
            }
            if (value.delta.created != outputs || value.delta.transaction_ids != ids ||
                value.delta.spent.size() != inputs.size())
                throw Error("cached ledger delta does not match its block");
            for (const auto& [point, coin] : value.delta.spent) {
                if (!inputs.contains(point) || coin.height >= block.header.height ||
                    coin.output.amount == 0 || coin.output.amount > MAX_MONEY ||
                    coin.output.scheme != ML_DSA_65 || is_zero(coin.output.owner))
                    throw Error("cached spent output is invalid");
            }
            if (verify) verify(id, value, headers);
            if (value.work > restored.work()) restored.tip_ = id;
            const auto body_hash = block_body_checksum(encode_block(block));
            if (undo) {
                // The storage source verified the encoded row and its checksum
                // before yielding it. Retain only that independently checked hash.
                append(id, ChainEntry{block.header, body_hash, value.work,
                                      value.state_hash, undo_items(value.delta)});
            } else {
                append(id, ChainEntry{block.header, body_hash, value.work, std::move(value.delta)});
            }
        });
    }
    if (imported && validated_arrivals != imported->snapshot.arrival_count)
        throw CoinViewError("imported metadata has extra arrivals beyond independently validated history");
    if (restored.tip_ != tip) throw Error("cached selected tip disagrees with cumulative work");
    if (restored.metadata_index_) {
#if defined(CUPID_STARTUP_TIMING) && CUPID_STARTUP_TIMING
        startup_timing::PhaseScope timing(startup_timing::Phase::metadata_active);
#endif
        auto current = tip;
        auto height = restored.tip_header().height;
        if (imported && height != imported->snapshot.active_height)
            throw CoinViewError("imported metadata active height differs from selected history");
        restored.metadata_build_.active_height = height;
        std::size_t written = 0;
        for (;;) {
            const auto record = restored.entry(current);
            if (record.header.height != height || (height == 0 && current != restored.genesis_))
                throw CoinViewError("restored active metadata ancestry is inconsistent");
            if (imported) {
                if (restored.active_id(height) != current)
                    throw CoinViewError("imported metadata active ancestry differs from selected history");
            } else {
                restored.metadata_build_.active = restored.metadata_index_->insert_ordered(restored.metadata_build_.active,
                    detail::OrderedMetadata::active, height, current, true);
                if (++written == detail::METADATA_INDEX_BUILD_BATCH) {
                    restored.metadata_index_->commit();
                    restored.metadata_index_->begin();
                    written = 0;
                }
            }
            if (height == 0) break;
            current = record.header.previous;
            --height;
        }
    } else restored.active_ = restored.path(tip);
    if (selected) restored.ledger_ = selected(tip);
    else {
        const auto height = restored.tip_header().height;
        for (std::uint64_t position = 1; position != 0 && position <= height; ++position) {
            connect(restored.ledger_, *restored.delta(restored.active_id(position)));
        }
    }
    if (restored.metadata_index_) {
#if defined(CUPID_STARTUP_TIMING) && CUPID_STARTUP_TIMING
        startup_timing::PhaseScope timing(startup_timing::Phase::metadata_records);
#endif
        if (imported)
            imported->finish_verified(restored.tip_, restored.tip_header().height, restored.work());
        else restored.metadata_index_->commit();
        restored.metadata_ = restored.metadata_index_->pin(restored.metadata_build_, restored.genesis_);
        restored.metadata_build_ = {};
        metadata_builder->publish(restored.metadata_);
    }
    return restored;
}
} // namespace cupid
