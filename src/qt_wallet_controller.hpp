// Copyright (c) 2026 The CupidCoin developers. Distributed under the MIT license.
#pragma once
#include "cupid/hd_wallet.hpp"
#include "cupid/node.hpp"
#include "cupid/fee_estimate.hpp"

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
};

/** Local regtest wallet controller. Holds the node directory lock while
 * connected. Only public vault state and an optional signed transaction are
 * retained; callers supply passphrases for each private operation. No RPC. */
class Controller {
public:
    void attach_node(const std::filesystem::path& directory);
    void detach_node() noexcept;
    bool has_node() const noexcept { return static_cast<bool>(node_); }
    const std::filesystem::path& node_directory() const;
    const Chain& chain() const;

    void create_vault(const std::filesystem::path& file, std::span<const Byte> passphrase);
    void open_vault(const std::filesystem::path& file, std::span<const Byte> passphrase);
    void close_vault() noexcept;
    bool has_vault() const noexcept { return !vault_.empty(); }
    const std::filesystem::path& vault_file() const { return vault_; }
    HdWalletState state() const { return state_; }
    std::span<const HdWalletAddress> owners() const { return owners_; }
    HdWalletAddress receive(std::span<const Byte> passphrase);
    void backup(const std::filesystem::path& destination, std::span<const Byte> passphrase,
                std::span<const Byte> destination_passphrase) const;
    void restore(const std::filesystem::path& source, std::span<const Byte> passphrase,
                 const std::filesystem::path& destination, std::span<const Byte> destination_passphrase);

    WatchBalance balance() const;
    HistoryPage history(std::uint64_t first, std::uint64_t count) const;
    PendingHistory pending() const;
    WatchUtxoPage utxos(std::uint64_t count, std::optional<WatchUtxoCursor> cursor = std::nullopt) const;
    FeeObservation observe_fees() const;

    /** Reserve fresh change and build a signed payment, without submitting.
     * The reservation remains consumed even if signing fails or review is discarded. */
    PaymentReview prepare(const Hash& recipient, Amount amount, Amount fee,
                          std::span<const Byte> passphrase);
    bool has_review() const noexcept { return draft_.has_value(); }
    void discard() noexcept { draft_.reset(); }
    /** Export exactly the reviewed transaction to a new file, without reservation. */
    void export_payment(const Hash& expected_txid, const std::filesystem::path& destination);
    /** Queue exactly the reviewed transaction through the node's validation. */
    Hash submit(const Hash& expected_txid);

private:
    struct Draft {
        PaymentReview review;
        Transaction transaction;
    };
    const Node& node() const;
    void require_vault() const;
    WatchOwners watch_owners() const;
    const Draft& checked_draft(const Hash& expected_txid) const;
    std::unique_ptr<Node> node_;
    std::filesystem::path vault_;
    HdWalletState state_{};
    std::vector<HdWalletAddress> owners_;
    std::optional<Draft> draft_;
};
} // namespace cupid::qt_wallet
