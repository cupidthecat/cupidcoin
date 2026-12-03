// Copyright (c) 2026 The CupidCoin developers. Distributed under the MIT license.
#pragma once
#include "cupid/crypto.hpp"

namespace cupid {
inline constexpr std::size_t REGTEST_WALLET_ROOT_BYTES = 48;
enum class WalletPurpose : std::uint8_t { receive = 0, change = 1 };

/** Experimental private derivation profiles for regtest and private-test, using ML-DSA-65.
 * The root must be uniformly random. Import checks length, not entropy. The
 * caller must erase its input and retain its own protected recovery material.
 * This profile is not a wallet file format, mnemonic or public derivation scheme.
 */
class TestWalletRoot {
public:
    explicit TestWalletRoot(std::span<const Byte> root, std::uint32_t network = REGTEST_NETWORK);
    ~TestWalletRoot();
    TestWalletRoot(const TestWalletRoot&) = delete;
    TestWalletRoot& operator=(const TestWalletRoot&) = delete;
    TestWalletRoot(TestWalletRoot&&) = delete;
    TestWalletRoot& operator=(TestWalletRoot&&) = delete;

    /** Derive a private seed for one account, purpose and index. Invalid
     * purposes and provider failures throw without returning key material.
     */
    MldsaSeed derive(std::uint32_t account, WalletPurpose purpose,
                     std::uint32_t index) const;
private:
    std::array<Byte, REGTEST_WALLET_ROOT_BYTES> root_{};
    const std::uint32_t network_;
};
/** Source compatibility for the original regtest-only callers. */
using RegtestWalletRoot = TestWalletRoot;
} // namespace cupid
