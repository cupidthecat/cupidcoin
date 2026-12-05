// Copyright (c) 2026 The CupidCoin developers. Distributed under the MIT license.
#pragma once
#include "cupid/fee_estimate.hpp"
#include <filesystem>

namespace cupid {
class Chain;

/** Validated local pending-pool score. The wall time belongs to expiry policy;
 * confirmation delays use selected block heights only. */
struct FeePoolEntry {
    Hash id;
    Amount fee;
    std::size_t bytes;
    std::uint64_t admitted_at{};
};

/** Local, disposable observation cache, owned by the serialized Node. */
class ConfirmationFeeEstimator {
public:
    explicit ConfirmationFeeEstimator(std::filesystem::path file);
    void load(const Chain& chain, std::span<const FeePoolEntry> pending, const Hash& policy) noexcept;
    /** Invalidate the previous same-tip snapshot durably before changing the
     * pool. Failure prevents that publication; no stale estimate is exposed. */
    void before_pool_change();
    /** Prepare both exact old/new observations before a replacement commits.
     * The returned estimator must only be moved into place after pool rename.
     * On failure the original observations remain available in memory. */
    ConfirmationFeeEstimator stage_replacement(const Chain& chain,
        std::span<const FeePoolEntry> before, std::span<const FeePoolEntry> after, const Hash& admitted);
    void unavailable(std::uint64_t height) noexcept;
    /** Called only after the corresponding pool and selected tip are published.
     * No estimator failure can undo a successful admission or block. */
    void published(const Chain& chain, std::span<const FeePoolEntry> pending,
        std::optional<Hash> newly_admitted = std::nullopt, bool extension = false,
        bool reorganization = false) noexcept;
    ConfirmationFeeEstimate estimate(const Chain& chain, std::span<const FeePoolEntry> pending,
        std::uint64_t target, std::optional<Hash> expected_tip) const;
private:
    enum class Outcome : Byte { pending, confirmed, removed };
    struct Record {
        std::uint64_t admitted;
        Amount fee;
        std::uint64_t bytes;
        Outcome outcome;
        std::uint64_t confirmed;
    };
    void persist(const Chain& chain, std::span<const FeePoolEntry> pending);
    Bytes encode(const Chain& chain, std::span<const FeePoolEntry> pending) const;
    void observe_publication(const Chain& chain, std::span<const FeePoolEntry> pending,
        std::optional<Hash> newly_admitted, bool extension, bool reorganization);
    void stabilize_replacement_snapshot();
    void reset(std::uint64_t height) noexcept;
    std::filesystem::path file_;
    Hash policy_{};
    std::uint64_t start_height_{};
    std::map<Hash, Record> records_;
    bool available_ = true;
    bool replacement_snapshot_ = false;
};
} // namespace cupid
