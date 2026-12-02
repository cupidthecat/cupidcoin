// Copyright (c) 2026 The CupidCoin developers. Distributed under the MIT license.
#pragma once
#include "cupid/types.hpp"
#include <filesystem>
#include <memory>
#include <string_view>

namespace cupid {
inline constexpr std::string_view SIGNING_CONTEXT = "CupidCoin/transaction/v1";
// H(tag,data) = SHA3-384(u32le(tag.size()) || tag || data).
Hash tagged_hash(std::string_view tag, std::span<const Byte> data);
Hash key_commitment(std::span<const Byte> public_key);
void require_crypto();
std::string crypto_version();

class KeyPair {
public:
    static KeyPair generate();
    static KeyPair load(const std::filesystem::path& file);
    void save(const std::filesystem::path& file) const;
    // Versioned, authenticated single-key wallet. Passphrases are never stored.
    static KeyPair load_encrypted(const std::filesystem::path& file, std::span<const Byte> passphrase);
    void save_encrypted(const std::filesystem::path& file, std::span<const Byte> passphrase) const;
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
