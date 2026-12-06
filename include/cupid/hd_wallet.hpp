// Copyright (c) 2026 The CupidCoin developers. Distributed under the MIT license.
#pragma once
#include "cupid/wallet_derivation.hpp"
#include "cupid/wallet_payment.hpp"
#include <functional>

namespace cupid {
class Node;
class WalletHistoryIndex;
#ifdef __linux__
class LocalRpcClient;
#endif
struct EconomicalPaymentPolicy;
inline constexpr std::uint32_t MAX_HD_WALLET_COUNT = 1'000'000;
inline constexpr std::uint32_t MAX_HD_EXPORT_PAGE = 128;
inline constexpr std::uint32_t MAX_HD_SPEND_OWNERS = 256;
inline constexpr std::uint32_t MAX_HD_MANIFEST_OWNERS = 1024;

/** Authenticated next indices for the selected account-zero derivation profile.
 * Private-test backups suspend issuance until the operator establishes safe bounds.
 */
struct HdWalletState {
    std::uint32_t receive_count = 0;
    std::uint32_t change_count = 0;
    bool issuance_suspended = false;
    bool operator==(const HdWalletState&) const = default;
};

/** Identity and counters authenticated against one exact encrypted envelope.
 * The envelope digest is a local change detector, not a recovery credential. */
struct HdWalletSnapshot {
    HdWalletState state;
    Hash anchor;
    Hash envelope;
    bool operator==(const HdWalletSnapshot&) const = default;
};

struct HdWalletAddress {
    WalletPurpose purpose;
    std::uint32_t index;
    Hash owner;
    bool operator==(const HdWalletAddress&) const = default;
};

/** Owner-private submission record shared with the graphical wallet. The
 * transaction is public data; the record checksum is not a MAC. */
struct HdWalletSubmission {
    Hash anchor;
    Hash genesis;
    Hash tip;
    HdWalletAddress change;
    Amount fee;
    HdWalletState recorded;
    HdWalletState current;
    Transaction transaction;
    Bytes record;
    std::optional<ReplacedPayment> replaced{};
    HdWalletState minimum_counts() const noexcept;
};

/** An issued owner and its private signing key. Keep these entries in memory
 * only as long as needed to construct and sign a transaction.
 */
struct HdWalletSpendKey {
    HdWalletAddress address;
    KeyPair key;
};

/** Receive keys followed by change keys in index order. The last entry is
 * the newly reserved change key; change identifies that exact entry.
 */
struct HdWalletSpendSession {
    std::vector<HdWalletSpendKey> keys;
    HdWalletAddress change;
};

/** A public payment request, its reserved change index and the distinct
 * input owner locators. Locators are hints and must be verified when signing. */
struct HdWalletPreparedPayment {
    PaymentRequest request;
    HdWalletAddress change;
    std::vector<HdWalletAddress> input_owners;
};

struct HdRecoveryAddress {
    HdWalletAddress address;
    std::optional<std::uint64_t> first_received_height;
    Amount confirmed{};
    Amount mature_next_block{};
};

/** One completed page of a bounded recovery scan. Balances include reserved
 * confirmed coins; pending receipts do not count as confirmed history. */
struct HdRecoveryPage {
    Hash tip;
    std::uint64_t tip_height;
    std::vector<HdRecoveryAddress> addresses;
};

/** Scanned counts are exclusive upper bounds, observed counts are one past
 * the last address seen on the selected chain (zero if none was seen).
 * Neither establishes the number of addresses previously issued. */
struct HdRecoveryScan {
    Hash tip;
    std::uint64_t tip_height;
    HdWalletState issued_at_start;
    HdWalletState scanned;
    HdWalletState observed;
};

/** File-backed deterministic test wallet. Each operation unlocks one vault
 * and releases its directory lock before returning. No chainstate is required.
 * Publication and updates are supported on validated Linux filesystems only.
 * Callers must keep separate paths for independent wallets.
 * An optional expected_envelope binds an operation to the digest of an
 * authenticated snapshot. The check takes place under the source directory
 * lock before changing counters or copying the vault.
 */
class TestHdWallet {
public:
    /** Generate a random 48-byte root and publish an empty encrypted vault. */
    static void create(const std::filesystem::path& file, std::span<const Byte> passphrase,
                       std::uint32_t network = REGTEST_NETWORK);
    /** Import an independently protected root and known issuance counts.
     * The caller must erase its input and authenticate its provenance.
     * An existing destination is never replaced. Private-test root imports
     * suspend issuance until separately authorized with resume_issuance().
     */
    static void recover(const std::filesystem::path& file, std::span<const Byte> passphrase,
                        std::span<const Byte> root, HdWalletState state,
                        std::uint32_t network = REGTEST_NETWORK);
    static HdWalletState load(const std::filesystem::path& file, std::span<const Byte> passphrase,
                              std::uint32_t network = REGTEST_NETWORK);
    static HdWalletSnapshot snapshot(const std::filesystem::path& file, std::span<const Byte> passphrase,
                                     std::uint32_t network = REGTEST_NETWORK);
    /** Re-encrypt the same vault under one directory lock. The optional envelope
     * digest binds an already open session to the reviewed ciphertext. */
    static HdWalletState rotate_passphrase(const std::filesystem::path& file,
        std::span<const Byte> old_passphrase, std::span<const Byte> new_passphrase,
        std::uint32_t network = REGTEST_NETWORK, std::optional<Hash> expected_envelope = std::nullopt);
    /** Read the saved submission under the wallet lock, without node access. */
    static std::optional<HdWalletSubmission> submission_recovery(const std::filesystem::path& file,
        std::span<const Byte> passphrase, std::uint32_t network = REGTEST_NETWORK);
    /** Explicitly abandon local tracking, only after authenticating the vault,
     * recording the issuance bounds, and matching the exact transaction ID. */
    static void abandon_submission(const std::filesystem::path& file, std::span<const Byte> passphrase,
        const Hash& expected_txid, std::uint32_t network = REGTEST_NETWORK);
    /** Return a newly issued owner only after its next index has been persisted. */
    static HdWalletAddress issue(const std::filesystem::path& file, std::span<const Byte> passphrase,
                                 WalletPurpose purpose, std::uint32_t network = REGTEST_NETWORK,
                                 std::optional<Hash> expected_envelope = std::nullopt);
    /** Derive the signing key for an already issued address. */
    static KeyPair key(const std::filesystem::path& file, std::span<const Byte> passphrase,
                       WalletPurpose purpose, std::uint32_t index,
                       std::uint32_t network = REGTEST_NETWORK);
    /** Authenticate one snapshot, derive every issued key and reserve one new
     * change key. Reject if the resulting total exceeds MAX_HD_SPEND_OWNERS.
     * Return only after persisting the incremented change counter. The
     * reservation remains consumed even if transaction construction fails.
     */
    static HdWalletSpendSession begin_spend(const std::filesystem::path& file,
                                            std::span<const Byte> passphrase,
                                            std::uint32_t network = REGTEST_NETWORK);
    /** Derive a bounded issued-key snapshot including an independently chosen,
     * already issued change index. Does not advance counters or establish that
     * the index is unused. Use a freshly issued change address for each request. */
    static HdWalletSpendSession resume_spend(const std::filesystem::path& file,
                                             std::span<const Byte> passphrase, std::uint32_t change_index,
                                             std::uint32_t network = REGTEST_NETWORK);
    /** Reserve change durably and select across all issued owners in bounded
     * pages. Caller serializes Node access. No input is reserved until submit.
     * No private keys are returned and the change index remains consumed if
     * preparation fails after publication. */
    static HdWalletPreparedPayment prepare_payment(const std::filesystem::path& file,
        std::span<const Byte> passphrase, const Node& node, const Hash& recipient,
        Amount amount, Amount fee, std::uint32_t network = REGTEST_NETWORK,
        std::optional<Hash> expected_envelope = std::nullopt);
    /** Reserve change, sign, publish the recovery record, and admit the exact
     * payment to the local node under one wallet lock. Acknowledge must
     * report and flush the receipt or throw; it must not reenter the wallet
     * or mutate Node. An interruption or failure before acknowledgement
     * retains any published record. Caller serializes Node access. */
    static void submit_payment(const std::filesystem::path& file, std::span<const Byte> passphrase,
        Node& node, const Hash& recipient, Amount amount, Amount fee,
        const std::function<void(const Transaction&, const HdWalletAddress&)>& acknowledge,
        std::uint32_t network = REGTEST_NETWORK);
    /** Sign and admit the exact reviewed replacement using already issued change.
     * Holds the same directory lock and uses the same receipt boundary as submit_payment. */
    static void submit_replacement(const std::filesystem::path& file, std::span<const Byte> passphrase,
        Node& node, std::uint32_t change_index, const Hash& original_id, const Hash& expected_txid,
        PaymentIntent intent,
        const std::function<void(const Transaction&, const HdWalletAddress&, const ReplacedPayment&)>& acknowledge,
        std::uint32_t network = REGTEST_NETWORK);
    /** Reserve change and prepare an unsigned request with the exact quoted
     * fee for its selected input/output counts. Review the returned absolute
     * fee and transaction ID before calling sign_payment. */
    static HdWalletPreparedPayment prepare_payment_at_rate(const std::filesystem::path& file,
        std::span<const Byte> passphrase, const Node& node, const Hash& recipient,
        Amount amount, Amount rate_per_kb, std::uint32_t network = REGTEST_NETWORK,
        std::optional<Hash> expected_envelope = std::nullopt);
    static HdWalletPreparedPayment prepare_payment_economical(const std::filesystem::path& file,
        std::span<const Byte> passphrase, const Node& node, const Hash& recipient,
        Amount amount, const EconomicalPaymentPolicy& policy, std::uint32_t network = REGTEST_NETWORK,
        std::optional<Hash> expected_envelope = std::nullopt);
    /** Sign only the authenticated previous outputs and independently derived
     * change owner. Supplied input locators must cover exactly the distinct
     * input owners and match the issued keys. Without locators, find the
     * owners in bounded public pages of the authenticated vault snapshot. */
    static Transaction sign_payment(const std::filesystem::path& file, std::span<const Byte> passphrase,
        const PaymentRequest& request, std::uint32_t change_index, const Hash& expected_txid,
        const Hash& recipient, Amount amount, Amount fee,
        std::span<const HdWalletAddress> input_owners = {},
        std::uint32_t network = REGTEST_NETWORK);
    /** Export a finite page of issued owner commitments; no private data leaves the vault. */
    static std::vector<HdWalletAddress> export_owners(const std::filesystem::path& file,
        std::span<const Byte> passphrase, WalletPurpose purpose, std::uint32_t start, std::uint32_t count,
        std::uint32_t network = REGTEST_NETWORK);
    /** Export a complete finite manifest from one authenticated vault snapshot.
     * Check the expected counters and receive-index-zero identity anchor before
     * deriving owners. Never truncate larger vaults or retain their private keys. */
    static std::vector<HdWalletAddress> export_issued_manifest(const std::filesystem::path& file,
        std::span<const Byte> passphrase, HdWalletState expected_state, const Hash& expected_anchor,
        std::uint32_t network = REGTEST_NETWORK);
    /** Preview a bounded page for recovery scanning, including unissued indices.
     * These owners are not reserved for receiving payments.
     */
    static std::vector<HdWalletAddress> recovery_owners(const std::filesystem::path& file,
        std::span<const Byte> passphrase, WalletPurpose purpose, std::uint32_t start, std::uint32_t count,
        std::uint32_t network = REGTEST_NETWORK);
    /** Scan receive/change indices [0, bounds) against all verified selected
     * blocks and checked UTXOs at one tip, including spent-only addresses.
     * Report each completed page; a failed scan returns no completion report.
     * The visitor must not reenter the vault or mutate Node. Counters are not
     * changed. Runtime scales with the explicit ranges and chain length. */
    static HdRecoveryScan scan_recovery(const std::filesystem::path& file, std::span<const Byte> passphrase,
        const Node& node, HdWalletState bounds, const std::function<void(const HdRecoveryPage&)>& visit = {},
        std::optional<Hash> expected_tip = std::nullopt, std::uint32_t network = REGTEST_NETWORK);
    /** Use a verified public history snapshot to find first receipts without
     * rereading all block bodies for each owner page. UTXO checks, explicit
     * ranges and issuance limitations are identical to scan_recovery. The
     * selected network must match the Node and authenticated vault profile.
     * Suspended wallets remain suspended. */
    static HdRecoveryScan scan_recovery_indexed(const std::filesystem::path& file,
        std::span<const Byte> passphrase, const WalletHistoryIndex& history, HdWalletState bounds,
        const std::function<void(const HdRecoveryPage&)>& visit = {},
        std::optional<Hash> expected_tip = std::nullopt, std::uint32_t network = REGTEST_NETWORK);
#ifdef __linux__
    /** Recover through the authenticated local socket in bounded public
     * requests. The vault is opened by the client. Pages and completion
     * describe only the selected tip and explicit bounds. */
    static HdRecoveryScan scan_recovery_rpc(const std::filesystem::path& file,
        std::span<const Byte> passphrase, const LocalRpcClient& rpc, HdWalletState bounds,
        const std::function<void(const HdRecoveryPage&)>& visit = {},
        std::optional<Hash> expected_tip = std::nullopt, std::uint32_t network = REGTEST_NETWORK);
#endif
    /** Advance both counters after recovering their safe upper bounds. No counter
     * may decrease or resume suspended issuance. A chain scan cannot discover
     * addresses that were never funded.
     */
    static void advance_recovery(const std::filesystem::path& file, std::span<const Byte> passphrase,
                                 HdWalletState state, std::uint32_t network = REGTEST_NETWORK,
                                 std::optional<Hash> expected_envelope = std::nullopt);
    /** Resume a suspended vault only after the operator confirms
     * independent upper bounds for both purposes and retires other issuing copies.
     * These bounds cannot be authenticated by blockchain history alone.
     */
    static void resume_issuance(const std::filesystem::path& file, std::span<const Byte> passphrase,
                               HdWalletState state, std::uint32_t network,
                               std::optional<Hash> expected_envelope = std::nullopt);
    /** Publish an authenticated snapshot under a new passphrase without changing
     * the source or an occupied destination. Private-test backups and restores
     * suspend issuance and reviewed signing in the destination.
     */
    static void backup(const std::filesystem::path& source, std::span<const Byte> source_passphrase,
                       const std::filesystem::path& destination, std::span<const Byte> destination_passphrase,
                       std::uint32_t network = REGTEST_NETWORK,
                       std::optional<Hash> expected_envelope = std::nullopt);
    static void restore(const std::filesystem::path& backup_file, std::span<const Byte> backup_passphrase,
                        const std::filesystem::path& destination, std::span<const Byte> destination_passphrase,
                        std::uint32_t network = REGTEST_NETWORK);
};
/** Source compatibility for existing regtest wallet callers. */
using RegtestHdWallet = TestHdWallet;
} // namespace cupid
