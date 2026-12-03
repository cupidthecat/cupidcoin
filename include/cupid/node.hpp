// Copyright (c) 2026 The CupidCoin developers. Distributed under the MIT license.
#pragma once
#include "cupid/chainstate.hpp"
#include "cupid/crypto.hpp"
#include "cupid/wallet_history.hpp"
#include "cupid/wallet_payment.hpp"
#include <chrono>
#include <limits>

namespace cupid {
inline constexpr std::size_t MAX_MEMPOOL_BYTES = 8'388'608;
inline constexpr std::size_t MAX_MEMPOOL_TXS = 256;

/** Local policy limits, including the serialized count and transaction lengths. */
struct MempoolLimits {
    std::size_t max_transactions = MAX_MEMPOOL_TXS;
    std::size_t max_bytes = MAX_MEMPOOL_BYTES;
};

struct WalletBalance {
    Amount confirmed{};
    Amount mature_next_block{};
};

enum class TransactionStatus : Byte { unknown = 0, pending = 1, confirmed = 2 };

struct TransactionObservation {
    Hash tip;
    std::uint64_t tip_height;
    TransactionStatus status;
};

/** Synchronous stream of bounded public owner sets. Return nullopt at the end.
 * The producer must not mutate or reenter the Node. */
using PaymentOwnerPages = std::function<std::optional<WatchOwners>()>;
inline constexpr std::size_t MAX_PAYMENT_OWNER_STREAM = 2'000'000;

/** Optional resource budget for bounded synchronous payment preparation.
 * Exhaustion rejects the whole request; it never returns a partial selection.
 * The deadline is cooperative: one storage read cannot be preempted. */
struct PaymentPreparationLimits {
    std::size_t coin_rows = std::numeric_limits<std::size_t>::max();
    std::size_t parent_blocks = MAX_INPUTS;
    std::optional<std::chrono::steady_clock::time_point> deadline;
};

class Node {
public:
    explicit Node(std::filesystem::path directory, ConsensusParams params = {},
                  ChainstateMode mode = ChainstateMode::normal, MempoolLimits limits = {});
    const Chain& chain() const { chainstate_.require_usable(); return chain_; }
    const std::vector<Transaction>& pending() const { chainstate_.require_usable(); return pending_.transactions; }
    /** Cached base ID at the same index as pending(). Caller serializes access. */
    Hash pending_id(std::size_t index) const {
        chainstate_.require_usable();
        return pending_.scores.at(index).id;
    }
    /** Borrow a validated pending transaction until the next Node mutation. */
    const Transaction* pending_transaction(const Hash& id) const;
    /** Query the selected chain and local pending pool by exact base transaction ID. */
    TransactionObservation transaction_status(const Hash& id) const;
    const std::filesystem::path& directory() const { return directory_; }
    bool recovered_tail() const { return log_.recovered_tail(); }
    bool loaded_chainstate() const { return chainstate_.loaded_cache(); }
    std::size_t replayed_blocks() const { return chainstate_.replayed_blocks(); }
    std::optional<StartupStorageReport> startup_storage_report() const {
        return chainstate_.startup_storage_report();
    }
    /** Read a verified, independently owned body; genesis is reconstructed from the parameters. */
    Block block(const Hash& id) const;
    /** Fully revalidate all stored branches and compare every cached ledger delta. */
    void verify() const;
    ChainChange accept_block(const Block& block, std::uint64_t now = unix_time());
    Hash submit(const Transaction& tx);
    /** Assemble an owned candidate from the selected tip and pending pool.
     * Releases its read snapshot before returning. Caller serializes access. */
    Block mining_template(const Hash& reward_owner, std::uint64_t now = unix_time()) const;
    Block mine(const Hash& reward_owner, std::uint64_t now = unix_time());
    Transaction payment(const KeyPair& wallet, const Hash& recipient,
                        Amount amount, Amount fee) const;
    /** Select and sign across a finite wallet key set. Change must belong to
     * that set; no input is reserved until submit succeeds. */
    Transaction payment(std::span<const KeyPair> wallets, const Hash& change_owner,
                        const Hash& recipient, Amount amount, Amount fee) const;
    /** Select mature unreserved inputs using only the owner's public commitment.
     * The request neither reserves inputs nor proves they remain spendable later.
     */
    PaymentRequest prepare_payment(const Hash& owner, const Hash& recipient,
                                   Amount amount, Amount fee) const;
    /** Prepare a version-three request using public owners and a designated
     * change owner in that set. The signer must independently authorize change. */
    PaymentRequest prepare_payment(const WatchOwners& owners, const Hash& change_owner,
                                   const Hash& recipient, Amount amount, Amount fee) const;
    /** Select once across all pages at the current selected tip. The change
     * owner must occur in the stream. Repeated owners across pages cannot
     * count the same coin twice. Caller serializes Node access. */
    PaymentRequest prepare_payment_batches(const PaymentOwnerPages& next, const Hash& change_owner,
                                           const Hash& recipient, Amount amount, Amount fee) const;
    /** Bounded variant for synchronous services; never returns a partial result. */
    PaymentRequest prepare_payment_batches(const PaymentOwnerPages& next, const Hash& change_owner,
                                           const Hash& recipient, Amount amount, Amount fee,
                                           const PaymentPreparationLimits& budget) const;
    /** Select a payment at an explicit atomic-unit rate per 1,000 framed
     * signed bytes. The actual fee equals the rounded quote for the selected
     * shape; excess input value is never silently donated as a fee. */
    PaymentRequest prepare_payment_batches_at_rate(const PaymentOwnerPages& next, const Hash& change_owner,
        const Hash& recipient, Amount amount, Amount rate_per_kb,
        const PaymentPreparationLimits& budget = {}) const;
    /** Check a signed payment against the selected coin snapshot for next-block
     * consensus validity. Does not reserve inputs or apply mempool policy. */
    void validate_payment(const Transaction& tx) const;
    Amount balance(const Hash& owner, bool mature_only = false) const;
    /** Confirmed and next-block mature amounts from the same selected tip.
     * Both include confirmed inputs reserved by a pending payment.
     */
    WalletBalance balances(const Hash& owner) const;
    /** Selected-tip aggregate balance for a bounded set of public owners.
     * Includes reserved confirmed outputs and checks indexed results against
     * the resident ledger. Caller serializes Node access. */
    WatchBalance watch_balance(const WatchOwners& owners) const;
    /** Inspect up to MAX_WATCH_UTXOS selected coins in owner/OutPoint order.
     * Each page visits all matching indexed rows and checks their completeness
     * in one resident-ledger pass; storage cost is not bounded by page size.
     * Only page-sized result storage is retained. Caller serializes Node access.
     * This is an inspection API, not a coin-control or signing interface. */
    WatchUtxoPage watch_utxos(const WatchOwners& owners, std::uint64_t count,
                             std::optional<WatchUtxoCursor> cursor = std::nullopt) const;
    /** Report current pending activity for an owner, without unlocking a wallet.
     * Resolve inputs in one checked selected-tip snapshot. Caller serializes Node
     * access. Missing or unreadable inputs abort the entire query. */
    PendingHistory pending_history(const Hash& owner) const;
    /** Each matching mempool transaction occurs once, with gross amounts
     * summed across the owners. Resolve every input in one checked snapshot. */
    PendingHistory pending_history(const WatchOwners& owners) const;
private:
    struct PendingScore {
        Hash id;
        Amount fee;
        std::size_t bytes;
    };
    struct PendingState {
        std::vector<Transaction> transactions;
        std::vector<PendingScore> scores;
        std::set<OutPoint> reserved;
        std::size_t bytes = 4;
    };
    static bool higher_fee_rate(const PendingScore& left, const PendingScore& right);
    /** Admit a validated, nonconflicting payment only if every eviction improves fee rate. */
    bool admit_pending(PendingState& state, const Transaction& tx, const Hash& id, Amount fee) const;
    void save_pending(const std::vector<Transaction>& transactions) const;
    void load_pending();
    /** Prepare policy state against the prospective selected ledger. At the final
     * representable height no next-block payment is eligible.
     */
    void reconsider_pending(PendingState& result, std::span<const Transaction> candidates,
                            const CoinView& view, std::uint64_t selected_height) const;
    struct PaymentSelection {
        Transaction transaction;
        std::vector<Coin> coins;
    };
    /** Shared selection at the selected tip; each coin corresponds to one input. */
    PaymentSelection select_payment(const WatchOwners& owners, const Hash& change_owner,
                                    const Hash& recipient, Amount amount, Amount fee) const;
    PaymentSelection select_payment(const PaymentOwnerPages& next, const Hash& change_owner,
                                    const Hash& recipient, Amount amount, Amount fee,
                                    const PaymentPreparationLimits& budget = {},
                                    std::optional<Amount> rate_per_kb = std::nullopt) const;
    PaymentRequest prepare_selected_payment(PaymentSelection selection, PaymentRequestMode mode,
                                            const PaymentPreparationLimits& budget = {}) const;
    std::filesystem::path directory_;
    Chain chain_;
    BlockLog log_;
    Chainstate chainstate_;
    MempoolLimits limits_;
    PendingState pending_;
};
} // namespace cupid
