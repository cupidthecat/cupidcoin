// Copyright (c) 2026 The CupidCoin developers. Distributed under the MIT license.
#pragma once
#include "cupid/chainstate.hpp"
#include "cupid/confirmation_fee_estimator.hpp"
#include "cupid/crypto.hpp"
#include "cupid/wallet_history.hpp"
#include "cupid/wallet_payment.hpp"
#include "cupid/wallet_economics.hpp"
#include <chrono>
#include <limits>

namespace cupid {
inline constexpr std::size_t MAX_MEMPOOL_BYTES = 8'388'608;
inline constexpr std::size_t MAX_MEMPOOL_TXS = 256;
inline constexpr std::uint64_t DEFAULT_MEMPOOL_AGE_SECONDS = 14 * 24 * 60 * 60;
// Authenticated owner queries have a shared finite cost per request.
inline constexpr std::size_t MAX_DISK_OWNER_SCAN_NODES = 8192;
inline constexpr auto DISK_OWNER_SCAN_TIME = std::chrono::milliseconds{500};

/** Local policy limits, including the serialized count and transaction lengths. */
struct MempoolLimits {
    std::size_t max_transactions = MAX_MEMPOOL_TXS;
    std::size_t max_bytes = MAX_MEMPOOL_BYTES;
    std::uint64_t max_age_seconds = DEFAULT_MEMPOOL_AGE_SECONDS;
};

/** Local admission clock, independent of block and peer timestamps. */
using MempoolClock = std::function<std::uint64_t()>;

/** The new pool is visible in this process, but its directory sync failed. */
class ReplacementPublicationUncertain : public Error {
public:
    using Error::Error;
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

enum class PaymentInputState : Byte { present = 1, missing = 2, reserved = 3 };

struct PaymentObservation {
    TransactionObservation transaction;
    // Only checked when the transaction is absent from the selected chain and pool.
    std::optional<PaymentInputState> inputs;
};

/** Synchronous stream of bounded public owner sets. Return nullopt at the end.
 * The producer must not mutate or reenter the Node. */
using PaymentOwnerPages = std::function<std::optional<WatchOwners>()>;
inline constexpr std::size_t MAX_PAYMENT_OWNER_STREAM = 2'000'000;

/** Optional resource budget for bounded synchronous payment preparation.
 * Coin-row work counts indexed rows in the reference format and authenticated
 * owner-index nodes in disk-selected mode: the prefix path and matching subtree.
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
                  ChainstateMode mode = ChainstateMode::normal, MempoolLimits limits = {},
                  MempoolClock clock = unix_time, std::optional<RestartAnchor> anchor = std::nullopt,
                  bool disk_selected = false, OmittedBodyPolicy body_policy = OmittedBodyPolicy::require_all,
                  const std::optional<VerifiedMetadataRestart>& verified_restart = {});
    const Chain& chain() const { chainstate_.require_usable(); return chain_; }
    const std::vector<Transaction>& pending() const { chainstate_.require_usable(); return pending_.transactions; }
    /** Cached base ID at the same index as pending(). Caller serializes access. */
    Hash pending_id(std::size_t index) const {
        chainstate_.require_usable();
        return pending_.scores.at(index).id;
    }
    /** Unix seconds at local admission, adjusted if the local clock moved back. */
    std::uint64_t pending_admitted_at(std::size_t index) const {
        chainstate_.require_usable();
        return pending_.scores.at(index).admitted_at;
    }
    /** Borrow a validated pending transaction until the next Node mutation. */
    const Transaction* pending_transaction(const Hash& id) const;
    /** Query the selected chain and local pending pool by exact base transaction ID. */
    TransactionObservation transaction_status(const Hash& id) const;
    PaymentObservation payment_status(const Transaction& tx) const;
    /** Estimate a rate from locally observed mature admission cohorts. */
    ConfirmationFeeEstimate estimate_confirmation_fee(std::uint64_t target,
        std::optional<Hash> expected_tip = std::nullopt) const;
    const std::filesystem::path& directory() const { return directory_; }
    bool recovered_tail() const { return log_.recovered_tail(); }
    bool loaded_chainstate() const { return chainstate_.loaded_cache(); }
    bool persistent_branches() const { return chainstate_.persistent_branches(); }
    RestartAnchor restart_anchor() const { return chainstate_.restart_anchor(chain_); }
    std::size_t replayed_blocks() const { return chainstate_.replayed_blocks(); }
    std::optional<StartupStorageReport> startup_storage_report() const {
        return chainstate_.startup_storage_report();
    }
    /** Read a verified, independently owned body; genesis is reconstructed from the parameters. */
    Block block(const Hash& id) const;
    /** Restore a known omitted body while the node owns its chainstate. */
    bool restore_omitted_body(const Block& block) { return chainstate_.restore_omitted_body(chain_, block); }
    void restore_omitted_branch(const Hash& target, std::optional<Hash> replay_through = {}) {
        chainstate_.restore_omitted_branch(chain_, target, replay_through);
    }
    /** Fully revalidate all stored branches and compare every cached ledger delta. */
    void verify() const;
    /** Compare selected state and stored authenticated roots against a chain
     * independently replayed by an administrative caller. Does not accept or
     * publish any state; the caller must have validated the supplied history. */
    void compare_replayed_state(const Chain& verified) const;
    SelectedStateCounts visit_selected_state(
        const std::function<void(const OutPoint&, const Coin&)>& coins,
        const std::function<void(const Hash&)>& history) const {
        return chainstate_.visit_selected_state(chain_, coins, history);
    }
    BranchGcReport collect_branch_garbage(std::optional<RestartAnchor> anchor = std::nullopt,
                                          std::optional<std::uint64_t> max_removals = std::nullopt) {
        return chainstate_.collect_branch_garbage(chain_, anchor, max_removals);
    }
    /** Explicit maintenance for enabled private indexes on the serialized owner. */
    PrivateIndexCollectionReport collect_private_indexes() {
        return chainstate_.collect_private_indexes(chain_);
    }
    ChainChange accept_block(const Block& block, std::uint64_t now = unix_time());
    /** Try an atomic losing/tied fork batch. Zero means the caller must use
     * ordinary per-block acceptance (ineligible batch or a consensus rejection
     * after rollback). No block is published on zero. Operational errors,
     * including ambiguous commit acknowledgement, propagate without retry.
     */
    std::size_t try_accept_losing_batch(std::span<const Block> blocks, std::uint64_t now = unix_time());
    Hash submit(const Transaction& tx);
    /** Replace exactly one unexpired pending payment with a fully signed
     * payment spending the same confirmed inputs. Both IDs and the exact new
     * absolute fee must be explicitly approved. No unrelated eviction. */
    Hash replace_pending(const Hash& old_id, const Transaction& tx, const Hash& expected_id, Amount expected_fee);
    /** Persist and remove expired reservations. Call from the serialized
     * owner before serving idle-pool queries or relaying pending payments.
     * Returns the number removed. A write failure leaves the live pool
     * unchanged; an already renamed file may be visible on disk.
     */
    std::size_t expire_pending();
    /** Assemble an owned candidate from the selected tip and pending pool.
     * Rejects if no timestamp is valid at now. Releases its read snapshot
     * before returning. Caller serializes access. */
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
    /** Reconstruct the unsigned base and authenticated parents of an unexpired
     * pending wallet payment. No coin selection, reservation or pool mutation.
     * An omitted parent body is reported by block ID. */
    PaymentRequest pending_payment_request(const Hash& id,
        const PaymentPreparationLimits& budget = {}) const;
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
    /** Opt-in wallet selection policy with bounded subset search and exact
     * independently reviewable fee and change. No input is reserved. */
    PaymentRequest prepare_payment_batches_economical(const PaymentOwnerPages& next, const Hash& change_owner,
        const Hash& recipient, Amount amount, const EconomicalPaymentPolicy& policy,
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
    friend class detail::RestartMetadataShadow;
    std::function<void()> disk_owner_scan_budget() const;
    WalletBalance balances_with_work(const Hash& owner, const std::function<void()>& charge) const;
    using PendingScore = FeePoolEntry;
    struct PendingState {
        std::vector<Transaction> transactions;
        std::vector<PendingScore> scores;
        std::set<OutPoint> reserved;
        std::size_t bytes = 4;
    };
    static bool higher_fee_rate(const PendingScore& left, const PendingScore& right);
    static void erase_pending(PendingState& state, std::size_t index);
    bool expired(std::uint64_t admitted_at, std::uint64_t now) const;
    bool needs_pending_maintenance(std::uint64_t now) const;
    void prune_pending(PendingState& state, std::uint64_t now) const;
    /** Admit a validated, nonconflicting payment only if every eviction improves fee rate. */
    bool admit_pending(PendingState& state, const Transaction& tx, const Hash& id, Amount fee,
                       std::uint64_t admitted_at) const;
    void save_pending(const PendingState& state, std::uint64_t now, bool* renamed = nullptr);
    /** Common same-tip pool publication path for admission and expiry. */
    void publish_pending(PendingState candidate, std::uint64_t now, std::optional<Hash> newly_admitted = std::nullopt);
    void load_pending();
    /** Prepare policy state against the prospective selected ledger. At the final
     * representable height no next-block payment is eligible.
     */
    void reconsider_pending(PendingState& result, const Transaction& tx,
                            const CoinView& view, std::uint64_t selected_height,
                            std::uint64_t admitted_at, std::uint64_t now) const;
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
    MempoolClock clock_;
    PendingState pending_;
    bool pending_directory_synced_ = false;
    ConfirmationFeeEstimator fee_estimator_;
};
} // namespace cupid
