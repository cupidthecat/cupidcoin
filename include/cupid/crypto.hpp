// Copyright (c) 2026 The CupidCoin developers. Distributed under the MIT license.
#pragma once
#include "cupid/types.hpp"
#include <filesystem>
#include <initializer_list>
#include <memory>
#include <optional>
#include <string_view>

namespace cupid {
inline constexpr std::string_view SIGNING_CONTEXT = "CupidCoin/transaction/v1";
// H(tag,data) = SHA3-384(u32le(tag.size()) || tag || data).
Hash tagged_hash(std::string_view tag, std::span<const Byte> data);
/** Hash consecutive byte ranges as one transcript without concatenating them. */
Hash tagged_hash_parts(std::string_view tag,
                       std::initializer_list<std::span<const Byte>> parts);
Hash key_commitment(std::span<const Byte> public_key);
void require_crypto();
std::string crypto_version();

inline constexpr std::size_t MLDSA_SEED_BYTES = 32;

/** Owns one ML-DSA key-generation seed. A transfer erases and invalidates the source.
 * The caller remains responsible for erasing the input buffer and any copies it
 * makes. This type does not test entropy quality or define a recovery phrase.
 */
class MldsaSeed {
public:
    explicit MldsaSeed(std::span<const Byte> bytes);
    ~MldsaSeed();
    MldsaSeed(const MldsaSeed&) = delete;
    MldsaSeed& operator=(const MldsaSeed&) = delete;
    MldsaSeed(MldsaSeed&& other) noexcept;
    MldsaSeed& operator=(MldsaSeed&& other) noexcept;
    bool valid() const noexcept { return valid_; }
    /** Borrowed secret bytes; the view expires when this seed moves or dies. */
    std::span<const Byte, MLDSA_SEED_BYTES> bytes() const &;
    std::span<const Byte, MLDSA_SEED_BYTES> bytes() const && = delete;
private:
    friend class KeyPair;
    MldsaSeed() noexcept = default;
    void clear() noexcept;
    std::array<Byte, MLDSA_SEED_BYTES> bytes_{};
    bool valid_ = false;
};

class KeyPair {
public:
    static KeyPair generate();
    /** Import and validate a seed-derived key pair. No external owner is authenticated.
     * Use from_seed when restoring a key with an independently known owner. */
    static KeyPair derive_from_seed(const MldsaSeed& seed);
    /** Restore the existing owner; a different identity is an error. */
    static KeyPair from_seed(const MldsaSeed& seed, const Hash& expected_owner);
    /** Return a retained seed only after reproducing the complete public key.
     * An expanded-only key can return nullopt. Unsupported provider operations
     * and failed or inconsistent exports throw; they never generate a new key.
     */
    std::optional<MldsaSeed> recovery_seed() const;
    static KeyPair load(const std::filesystem::path& file);
    void save(const std::filesystem::path& file) const;
    // Versioned, authenticated single-key wallet. Passphrases are never stored.
    static KeyPair load_encrypted(const std::filesystem::path& file, std::span<const Byte> passphrase);
    void save_encrypted(const std::filesystem::path& file, std::span<const Byte> passphrase) const;
    /** Re-encrypt the same authenticated private-key payload and return its owner.
     * Linux only. Caller must hold the wallet directory lock. Older backups
     * retain their former passphrases. An error after rename leaves the new file
     * in place and reports uncertain durability. */
    static Hash rotate_encrypted(const std::filesystem::path& file,
                                 std::span<const Byte> old_passphrase,
                                 std::span<const Byte> new_passphrase);
    Bytes public_key() const;
    Bytes sign(std::span<const Byte> message) const;
    Hash owner() const;
private:
    explicit KeyPair(std::shared_ptr<void> key);
    std::shared_ptr<void> key_;
};
inline constexpr std::size_t MAX_WALLET_PASSPHRASE_BYTES = 1024;
inline constexpr std::size_t MIN_NEW_WALLET_PASSPHRASE_BYTES = 12;
bool verify_signature(std::span<const Byte> public_key, std::span<const Byte> signature,
                      std::span<const Byte> message);
} // namespace cupid
