// Copyright (c) 2026 The CupidCoin developers. Distributed under the MIT license.
#pragma once
#include "cupid/crypto.hpp"

namespace cupid {
inline constexpr std::size_t REGTEST_WALLET_ROOT_BYTES = 48;
enum class WalletPurpose : std::uint8_t { receive = 0, change = 1 };

/** Experimental private derivation profile, restricted to regtest and ML-DSA-65.
 * The root must be uniformly random. Import checks length, not entropy. The
 * caller must erase its input and retain its own protected recovery material.
 * This profile is not a wallet file format, mnemonic or public derivation scheme.
 */
class RegtestWalletRoot {
public:
    explicit RegtestWalletRoot(std::span<const Byte> root);
    ~RegtestWalletRoot();
    RegtestWalletRoot(const RegtestWalletRoot&) = delete;
    RegtestWalletRoot& operator=(const RegtestWalletRoot&) = delete;
    RegtestWalletRoot(RegtestWalletRoot&&) = delete;
    RegtestWalletRoot& operator=(RegtestWalletRoot&&) = delete;

    /** Derive a private seed for one account, purpose and index. Invalid
     * purposes and provider failures throw without returning key material.
     */
    MldsaSeed derive(std::uint32_t account, WalletPurpose purpose,
                     std::uint32_t index) const;
private:
    std::array<Byte, REGTEST_WALLET_ROOT_BYTES> root_{};
};
} // namespace cupid
