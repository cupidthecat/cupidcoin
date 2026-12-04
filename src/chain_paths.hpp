// Copyright (c) 2026 The CupidCoin developers. Distributed under the MIT license.
#pragma once
#include "chain_metadata_index.hpp"
#include <limits>

namespace cupid::detail {

/** Borrow the already prepared resident path without copying its identifiers. */
class SpanBlockPath final : public BlockPath {
public:
    explicit SpanBlockPath(std::span<const Hash> values) noexcept : values_(values) {}
    std::uint64_t size() const noexcept override { return values_.size(); }
    Hash at(std::uint64_t ordinal) const override {
        if (ordinal >= values_.size()) throw Error("block path ordinal is outside its range");
        return values_[static_cast<std::size_t>(ordinal)];
    }
private:
    std::span<const Hash> values_;
};

/** Read a fixed range from one captured active-height root. Changing the
 * workspace's published snapshot cannot redirect this borrowed path.
 */
class IndexedBlockPath final : public BlockPath {
public:
    IndexedBlockPath(const ChainMetadataIndex& index, MetadataLeasePtr lease,
                     std::uint64_t first, std::uint64_t count, bool descending)
        : index_(index), lease_(std::move(lease)), guard_(index.hold_path(lease_)),
          first_(first), count_(count), descending_(descending) {
        if (count != 0 &&
            (descending ? count - 1 > first :
                          count - 1 > std::numeric_limits<std::uint64_t>::max() - first))
            throw Error("indexed block path height range overflows");
    }
    std::uint64_t size() const noexcept override { return count_; }
    Hash at(std::uint64_t ordinal) const override {
        if (ordinal >= count_) throw Error("block path ordinal is outside its range");
        const auto height = descending_ ? first_ - ordinal : first_ + ordinal;
        return index_.ordered(lease_, OrderedMetadata::active, height);
    }
private:
    const ChainMetadataIndex& index_;
    MetadataLeasePtr lease_;
    ChainMetadataIndex::PathGuard guard_;
    std::uint64_t first_, count_;
    bool descending_;
};

} // namespace cupid::detail
