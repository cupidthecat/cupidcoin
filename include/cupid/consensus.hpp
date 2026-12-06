// Copyright (c) 2026 The CupidCoin developers. Distributed under the MIT license.
#pragma once
#include "cupid/codec.hpp"

#include <optional>

namespace cupid {
/** A checked protocol rule rejected the candidate under the supplied ledger and
 * parameters. Pending recovery may discard a payment on this outcome.
 */
class ConsensusViolation : public Error {
public:
    using Error::Error;
};

/** A lookup failed operationally; this does not establish consensus invalidity. */
class CoinViewError : public Error {
public:
    using Error::Error;
};

/** Read one immutable logical ledger during a validation call. The caller keeps
 * the view and its backing snapshot alive and unchanged until validation ends.
 * Returned coins are owned values. Absence is nullopt/false; unavailable, corrupt,
 * or stale backing state must throw CoinViewError instead of reporting absence.
 */
class CoinView {
public:
    virtual ~CoinView() = default;
    virtual std::optional<Coin> coin(const OutPoint& point) const = 0;
    virtual bool contains_transaction(const Hash& id) const = 0;
    /** True only when both the UTXO set and transaction history are empty. */
    virtual bool empty() const = 0;
};

/** Borrow a Ledger for synchronous validation; returned coin values do not alias it. */
class LedgerCoinView final : public CoinView {
public:
    explicit LedgerCoinView(const Ledger& ledger) noexcept : ledger_(ledger) {}
    LedgerCoinView(Ledger&&) = delete;
    LedgerCoinView(const Ledger&&) = delete;
    std::optional<Coin> coin(const OutPoint& point) const override;
    bool contains_transaction(const Hash& id) const override;
    bool empty() const override;
private:
    const Ledger& ledger_;
};

/** Net changes from a block's parent to its validated ledger. All values are owned.
 * Outputs created and consumed within the block appear in neither coin map;
 * their transaction identifiers remain in history.
 */
struct LedgerDelta {
    Utxos spent;
    Utxos created;
    std::set<Hash> transaction_ids;
    bool operator==(const LedgerDelta&) const = default;
};

Amount subsidy(std::uint64_t height, const ConsensusParams& params);
Hash target_from_bits(std::uint32_t bits);
std::uint32_t bits_from_target(const Hash& target);
bool valid_proof(const BlockHeader& header, const ConsensusParams& params);
Work block_work(std::uint32_t bits);
Work add_work(const Work& left, const Work& right);
std::uint32_t required_bits(const std::vector<BlockHeader>& ancestry,
                            const ConsensusParams& params);
std::uint64_t median_time(const std::vector<BlockHeader>& ancestry);
/** The future-time limit is inclusive; compare by subtraction to avoid overflow. */
constexpr bool timestamp_too_far_in_future(std::uint64_t timestamp, std::uint64_t now,
                                           const ConsensusParams& params) noexcept {
    return timestamp > now && timestamp - now > params.max_future_seconds;
}
/** Check a non-genesis header before performing any ledger work. */
void validate_header(const BlockHeader& header, const std::vector<BlockHeader>& ancestry,
                     const ConsensusParams& params, std::uint64_t now);
/** Validate a regular transaction without changing the ledger; return its fee. */
Amount check_transaction(const Transaction& tx, const CoinView& view, std::uint64_t height,
                         const ConsensusParams& params);
/** Compatibility adapter to the same validator for an in-memory Ledger. */
Amount check_transaction(const Transaction& tx, const Ledger& ledger, std::uint64_t height,
                         const ConsensusParams& params);
/** Apply a regular transaction atomically; exceptions leave the ledger unchanged. */
Amount apply_transaction(const Transaction& tx, Ledger& ledger, std::uint64_t height,
                         const ConsensusParams& params);
/** Validate against an immutable parent using storage proportional to the block's
 * changes. The parent must represent the supplied ancestry's selected state.
 */
LedgerDelta validate_block_delta(const Block& block, const std::vector<BlockHeader>& ancestry,
                                const CoinView& parent, const ConsensusParams& params,
                                std::uint64_t now);
/** Compatibility adapter; consensus and sparse staging are shared with CoinView. */
LedgerDelta validate_block_delta(const Block& block, const std::vector<BlockHeader>& ancestry,
                                const Ledger& parent, const ConsensusParams& params,
                                std::uint64_t now);
/** Validate a block and materialize its complete resulting ledger. */
Ledger validate_block(const Block& block, const std::vector<BlockHeader>& ancestry,
                      const Ledger& parent, const ConsensusParams& params,
                      std::uint64_t now);
Block genesis_block(const ConsensusParams& params);
/** Search at most max_attempts from header.nonce. On exhaustion, retain the
 * next nonce so the caller can continue the same work in a later batch. */
bool search_header(BlockHeader& header, const ConsensusParams& params, std::uint64_t max_attempts);
void mine_header(BlockHeader& header, const ConsensusParams& params,
                 std::uint64_t max_attempts = 10'000'000);
} // namespace cupid
