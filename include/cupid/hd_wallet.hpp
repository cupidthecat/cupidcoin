// Copyright (c) 2026 The CupidCoin developers. Distributed under the MIT license.
#pragma once
#include "cupid/wallet_derivation.hpp"

namespace cupid {
inline constexpr std::uint32_t MAX_HD_WALLET_COUNT = 1'000'000;
inline constexpr std::uint32_t MAX_HD_EXPORT_PAGE = 128;
inline constexpr std::uint32_t MAX_HD_SPEND_OWNERS = 256;

/** Authenticated next indices for the account-zero regtest derivation profile. */
struct HdWalletState {
    std::uint32_t receive_count = 0;
    std::uint32_t change_count = 0;
    bool operator==(const HdWalletState&) const = default;
};

struct HdWalletAddress {
    WalletPurpose purpose;
    std::uint32_t index;
    Hash owner;
    bool operator==(const HdWalletAddress&) const = default;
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

/** File-backed deterministic regtest wallet. Each operation unlocks one vault
 * and releases its directory lock before returning. No chainstate is required.
 * Publication and updates are supported on validated Linux filesystems only.
 * Callers must keep separate paths for independent wallets.
 */
class RegtestHdWallet {
public:
    /** Generate a random 48-byte root and publish an empty encrypted vault. */
    static void create(const std::filesystem::path& file, std::span<const Byte> passphrase);
    /** Import an independently protected root and known issuance counts.
     * The caller must erase its input and authenticate its provenance.
     * An existing destination is never replaced.
     */
    static void recover(const std::filesystem::path& file, std::span<const Byte> passphrase,
                        std::span<const Byte> root, HdWalletState state);
    static HdWalletState load(const std::filesystem::path& file, std::span<const Byte> passphrase);
    /** Return a newly issued owner only after its next index has been persisted. */
    static HdWalletAddress issue(const std::filesystem::path& file, std::span<const Byte> passphrase,
                                 WalletPurpose purpose);
    /** Derive the signing key for an already issued address. */
    static KeyPair key(const std::filesystem::path& file, std::span<const Byte> passphrase,
                       WalletPurpose purpose, std::uint32_t index);
    /** Authenticate one snapshot, derive every issued key and reserve one new
     * change key. Reject if the resulting total exceeds MAX_HD_SPEND_OWNERS.
     * Return only after persisting the incremented change counter. The
     * reservation remains consumed even if transaction construction fails.
     */
    static HdWalletSpendSession begin_spend(const std::filesystem::path& file,
                                            std::span<const Byte> passphrase);
    /** Derive a bounded issued-key snapshot including an independently chosen,
     * already issued change index. Does not advance counters or establish that
     * the index is unused. Use a freshly issued change address for each request. */
    static HdWalletSpendSession resume_spend(const std::filesystem::path& file,
                                             std::span<const Byte> passphrase, std::uint32_t change_index);
    /** Export a finite page of issued owner commitments; no private data leaves the vault. */
    static std::vector<HdWalletAddress> export_owners(const std::filesystem::path& file,
        std::span<const Byte> passphrase, WalletPurpose purpose, std::uint32_t start, std::uint32_t count);
    /** Preview a bounded page for recovery scanning, including unissued indices.
     * These owners are not reserved for receiving payments.
     */
    static std::vector<HdWalletAddress> recovery_owners(const std::filesystem::path& file,
        std::span<const Byte> passphrase, WalletPurpose purpose, std::uint32_t start, std::uint32_t count);
    /** Advance both counters after recovering their safe upper bounds. No counter
     * may decrease. A chain scan cannot discover addresses that were never funded.
     */
    static void advance_recovery(const std::filesystem::path& file, std::span<const Byte> passphrase,
                                 HdWalletState state);
    /** Publish an authenticated snapshot under a new passphrase without changing
     * the source or an occupied destination. Restores use the same operation.
     */
    static void backup(const std::filesystem::path& source, std::span<const Byte> source_passphrase,
                       const std::filesystem::path& destination, std::span<const Byte> destination_passphrase);
    static void restore(const std::filesystem::path& backup_file, std::span<const Byte> backup_passphrase,
                        const std::filesystem::path& destination, std::span<const Byte> destination_passphrase);
};
} // namespace cupid
