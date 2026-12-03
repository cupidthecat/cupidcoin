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
};

enum class SubmissionStatus { unknown, pending, confirmed };

/** Regtest controller with explicit direct or same-UID RPC access.
 * Private keys and passphrases remain local and scoped to wallet operations.
 * The RPC mode never constructs or locks a Node. */
class Controller {
public:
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
    std::span<const HdWalletAddress> owners() const { return owners_; }
    HdWalletAddress receive(std::span<const Byte> passphrase);
    /** Issue a fresh change index for an independently prepared offline request. */
    HdWalletAddress reserve_change(std::span<const Byte> passphrase);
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
        return watch_only_ ? watch_only_->values().size() : owners_.size();
    }

    /** Preview addresses for manual recovery. This does not issue addresses. */
    std::vector<HdWalletAddress> recovery_owners(WalletPurpose purpose, std::uint32_t start,
        std::uint32_t count, std::span<const Byte> passphrase) const;
    WatchBalance inspect_owners(const WatchOwners& owners) const;
    /** Caller establishes conservative issuance counts independently.
     * A zero balance cannot establish an unused index. */
    void advance_recovery(HdWalletState counts, std::span<const Byte> passphrase);

    WatchBalance balance() const;
    HistoryPage history(std::uint64_t first, std::uint64_t count,
                        std::optional<Hash> expected_tip = std::nullopt) const;
    PendingHistory pending() const;
    WatchUtxoPage utxos(std::uint64_t count, std::optional<WatchUtxoCursor> cursor = std::nullopt) const;
    FeeObservation observe_fees() const;

    /** Reserve fresh change and build a signed payment, without submitting.
     * The reservation remains consumed even if signing fails or review is discarded. */
    PaymentReview prepare(const Hash& recipient, Amount amount, Amount fee,
                          std::span<const Byte> passphrase);
    /** Sign a multi-owner request against independently established intent and
     * an already issued change index, with no node attached. Export only. */
    PaymentReview prepare_offline(const PaymentRequest& request, const Hash& expected_txid,
        std::uint32_t change_index, const Hash& recipient, Amount amount, Amount fee,
        std::span<const Byte> passphrase);
    bool has_review() const noexcept { return draft_.has_value(); }
    bool submission_uncertain() const noexcept { return draft_ && draft_->uncertain; }
    void discard();
    /** Explicitly abandon an unresolved submission; no cancellation occurs. */
    void forget_uncertain();
    /** Look for the exact ID in pending and bounded recent confirmed history.
     * Absence is not proof of rejection. Never retries submission. */
    SubmissionStatus check_submission(const Hash& expected_txid);
    /** Export exact signed bytes; retain unresolved submission state if any.
     * An export is not evidence that the inputs remain unspent. */
    void export_payment(const Hash& expected_txid, const std::filesystem::path& destination);
    /** Queue exactly the reviewed transaction through the node's validation. */
    Hash submit(const Hash& expected_txid);

private:
    struct Draft {
        PaymentReview review;
        Transaction transaction;
        bool uncertain = false;
    };
    const Node& node() const;
    void require_vault() const;
    void require_subject() const;
    void require_resolved() const;
    HdWalletAddress issue(WalletPurpose purpose, std::span<const Byte> passphrase);
    WatchOwners watch_owners() const;
    const Draft& checked_draft(const Hash& expected_txid) const;
    std::unique_ptr<Node> node_;
    std::unique_ptr<LocalRpcClient> rpc_;
    std::filesystem::path node_directory_;
    std::filesystem::path vault_;
    HdWalletState state_{};
    std::vector<HdWalletAddress> owners_;
    std::optional<WatchOwners> watch_only_;
    std::optional<Draft> draft_;
};
} // namespace cupid::qt_wallet
