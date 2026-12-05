// Copyright (c) 2026 The CupidCoin developers. Distributed under the MIT license.
#pragma once
#include "cupid/hd_wallet.hpp"
#include "cupid/node.hpp"
#include "cupid/fee_estimate.hpp"
#include "cupid/local_rpc.hpp"

namespace cupid::qt_wallet {
struct PaymentReview {
    Hash txid;
    Hash tip;
    Hash recipient;
    Amount amount;
    Amount fee;
    HdWalletAddress change;
    Amount change_amount;
    std::size_t input_count;
    std::size_t bytes;
    bool offline = false;
    std::optional<Amount> rate_per_kb{};
    std::optional<EconomicalPaymentPolicy> policy{};
    Amount excess_fee{};
    std::vector<std::pair<OutPoint, TxOutput>> policy_inputs{};
    std::optional<ReplacedPayment> replaced{};
};

/** Test-network controller with explicit direct or same-UID RPC access.
 * Private keys and passphrases remain local and scoped to wallet operations.
 * The RPC mode never constructs or locks a Node. */
class Controller {
public:
    explicit Controller(ConsensusParams params = {});
    std::uint32_t network() const noexcept { return params_.network; }
    void attach_node(const std::filesystem::path& directory);
    void attach_rpc(const std::filesystem::path& directory);
    void detach_node();
    bool has_node() const noexcept { return node_ || rpc_; }
    bool uses_rpc() const noexcept { return static_cast<bool>(rpc_); }
    const std::filesystem::path& node_directory() const;
    LocalRpcInfo info() const;

    void create_vault(const std::filesystem::path& file, std::span<const Byte> passphrase);
    void open_vault(const std::filesystem::path& file, std::span<const Byte> passphrase);
    void close_vault();
    bool has_vault() const noexcept { return !vault_.empty(); }
    const std::filesystem::path& vault_file() const { return vault_; }
    HdWalletState state() const { return state_; }
    /** All issued owners only when the vault fits the finite watch limit. */
    std::span<const HdWalletAddress> owners() const { return owners_; }
    HdWalletAddress receive(std::span<const Byte> passphrase);
    /** Issue a fresh change index for an independently prepared offline request. */
    HdWalletAddress reserve_change(std::span<const Byte> passphrase);
    void rotate_passphrase(std::span<const Byte> old_passphrase, std::span<const Byte> new_passphrase);
    void backup(const std::filesystem::path& destination, std::span<const Byte> passphrase,
                std::span<const Byte> destination_passphrase) const;
    void restore(const std::filesystem::path& source, std::span<const Byte> passphrase,
                 const std::filesystem::path& destination, std::span<const Byte> destination_passphrase);

    /** Inspect a finite explicit owner set without accessing a vault. */
    void open_watch_only(const WatchOwners& owners);
    void close_watch_only() noexcept { watch_only_.reset(); }
    bool has_watch_only() const noexcept { return watch_only_.has_value(); }
    bool has_subject() const noexcept { return has_vault() || has_watch_only(); }
    std::size_t owner_count() const noexcept {
        return watch_only_ ? watch_only_->values().size() : state_.receive_count + state_.change_count;
    }
    bool has_full_view() const noexcept { return has_subject() && owner_count() <= MAX_WATCH_OWNERS; }
    bool has_public_view() const noexcept { return has_full_view() || view_page_.has_value(); }
    /** Select a bounded issued page for inspection, not payment selection. */
    void select_issued_page(WalletPurpose purpose, std::uint32_t start, std::uint32_t count,
                            std::span<const Byte> passphrase);
    void clear_issued_page() noexcept { view_page_.reset(); }
    std::size_t view_owner_count() const noexcept {
        return view_page_ ? view_page_->values().size() : (has_full_view() ? owner_count() : 0);
    }
    bool has_issued_page() const noexcept { return view_page_.has_value(); }
    bool can_prepare() const noexcept {
        return has_vault() && has_node() && !has_review() && !state_.issuance_suspended && owner_count() != 0 &&
            state_.change_count < MAX_HD_WALLET_COUNT &&
            (!uses_rpc() || owner_count() < MAX_LOCAL_RPC_PAYMENT_OWNERS);
    }
    bool can_prepare_replacement() const noexcept {
        return has_vault() && has_node() && !has_review() && !state_.issuance_suspended && state_.change_count != 0;
    }

    /** Preview addresses for manual recovery. This does not issue addresses. */
    std::vector<HdWalletAddress> recovery_owners(WalletPurpose purpose, std::uint32_t start,
        std::uint32_t count, std::span<const Byte> passphrase) const;
    WatchBalance inspect_owners(const WatchOwners& owners) const;
    /** Direct-only scan; callbacks must not reenter the controller. */
    HdRecoveryScan scan_recovery(HdWalletState bounds, std::span<const Byte> passphrase,
        const std::function<void(const HdRecoveryPage&)>& visit = {}) const;
    /** Caller establishes conservative issuance counts independently.
     * A zero balance cannot establish an unused index. */
    void advance_recovery(HdWalletState counts, std::span<const Byte> passphrase);
    /** Caller confirms independent issuance bounds and retirement of other issuing copies. */
    void resume_issuance(HdWalletState counts, std::span<const Byte> passphrase);

    WatchBalance balance() const;
    HistoryPage history(std::uint64_t first, std::uint64_t count,
                        std::optional<Hash> expected_tip = std::nullopt) const;
    PendingHistory pending() const;
    WatchUtxoPage utxos(std::uint64_t count, std::optional<WatchUtxoCursor> cursor = std::nullopt) const;
    FeeObservation observe_fees() const;
    ConfirmationFeeEstimate estimate_fee(std::uint64_t target) const;

    /** Reserve fresh change and build a signed payment, without submitting.
     * The reservation remains consumed even if signing fails or review is discarded. */
    PaymentReview prepare(const Hash& recipient, Amount amount, Amount fee,
                          std::span<const Byte> passphrase);
    /** Prepare at an explicit atomic-unit rate per 1,000 framed bytes.
     * The caller must approve the authenticated exact fee and unsigned ID
     * before signing. Declining consumes the reserved change index only.
     * The approval callback must not reenter the controller. */
    std::optional<PaymentReview> prepare_at_rate(const Hash& recipient, Amount amount, Amount rate_per_kb,
        std::span<const Byte> passphrase, const std::function<bool(const PaymentReview&)>& approve);
    std::optional<PaymentReview> prepare_economical(const Hash& recipient, Amount amount,
        EconomicalPaymentPolicy policy, std::span<const Byte> passphrase,
        const std::function<bool(const PaymentReview&)>& approve);
    /** Review the exact replacement before signing. The operator supplies the
     * original payment intent and its issued change index. */
    std::optional<PaymentReview> prepare_replacement(const Hash& original_id, std::uint32_t change_index,
        const Hash& recipient, Amount amount, Amount fee, std::span<const Byte> passphrase,
        const std::function<bool(const PaymentReview&)>& approve);
    /** Sign a multi-owner request against independently established intent and
     * an already issued change index, with no node attached. Export only. */
    PaymentReview prepare_offline(const PaymentRequest& request, const Hash& expected_txid,
        std::uint32_t change_index, const Hash& recipient, Amount amount, Amount fee,
        std::span<const Byte> passphrase);
    bool has_review() const noexcept { return draft_.has_value(); }
    const PaymentReview* review() const noexcept { return draft_ ? &draft_->review : nullptr; }
    bool submission_uncertain() const noexcept { return draft_ && !draft_->record.empty(); }
    /** Recorded issuance bounds, including those missing from a restored vault. */
    HdWalletState minimum_recovery_counts() const noexcept;
    void discard();
    /** Explicitly abandon an unresolved submission; no cancellation occurs. */
    void forget_uncertain();
    /** Look for the exact ID in the local pool and the full selected chain.
     * Unknown results and unrecorded issuance bounds retain the saved record. */
    PaymentObservation check_submission(const Hash& expected_txid);
    std::optional<TransactionObservation> observe_replaced_payment() const;
    /** Export exact signed bytes; retain unresolved submission state if any.
     * An export is not evidence that the inputs remain unspent. */
    void export_payment(const Hash& expected_txid, const std::filesystem::path& destination);
    /** Queue exactly the reviewed transaction through the node's validation. */
    Hash submit(const Hash& expected_txid);

private:
    struct Draft {
        PaymentReview review;
        Transaction transaction;
        Bytes record{};
        HdWalletState issued_at_submission{};
    };
    const Node& node() const;
    void require_vault() const;
    void require_subject() const;
    void require_public_view() const;
    void verify_vault(std::span<const Byte> passphrase) const;
    void refresh_vault(HdWalletState expected, std::span<const Byte> passphrase);
    void require_resolved() const;
    void persist_recovery(HdWalletState counts, std::span<const Byte> passphrase, bool resume);
    HdWalletAddress issue(WalletPurpose purpose, std::span<const Byte> passphrase);
    WatchOwners watch_owners() const;
    std::optional<PaymentReview> prepare_payment(const Hash& recipient, Amount amount, Amount fee_or_rate,
        std::span<const Byte> passphrase, bool rate_based,
        const std::function<bool(const PaymentReview&)>& approve,
        const EconomicalPaymentPolicy* policy = nullptr);
    const Draft& checked_draft(const Hash& expected_txid) const;
    std::optional<Draft> read_submission(const std::filesystem::path& vault, const Hash& anchor,
                                        HdWalletState state, std::span<const Byte> passphrase) const;
    /** Caller holds the wallet directory lock. */
    void persist_submission(Draft& draft);
    void clear_submission();
    void clear_submission_locked();
    const ConsensusParams params_;
    std::unique_ptr<Node> node_;
    std::unique_ptr<LocalRpcClient> rpc_;
    std::filesystem::path node_directory_;
    std::filesystem::path vault_;
    HdWalletState state_{};
    Hash vault_anchor_{};
    Hash vault_envelope_{};
    std::vector<HdWalletAddress> owners_;
    std::optional<WatchOwners> watch_only_;
    std::optional<WatchOwners> view_page_;
    std::optional<Draft> draft_;
};
} // namespace cupid::qt_wallet
