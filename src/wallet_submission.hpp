// Copyright (c) 2026 The CupidCoin developers. Distributed under the MIT license.
#pragma once
#include "cupid/hd_wallet.hpp"

namespace cupid::wallet_submission {
std::filesystem::path path(const std::filesystem::path& vault, const Hash& anchor);
Hash envelope_digest(std::span<const Byte> ciphertext);
/** Caller holds the wallet directory lock. Compare with an authenticated snapshot. */
void require_envelope(const std::filesystem::path& vault, const Hash& expected, std::uint32_t network);
/** Caller holds the wallet directory lock. */
std::optional<HdWalletSubmission> read(const std::filesystem::path& vault, const TestWalletRoot& root,
    HdWalletState current, std::uint32_t network);
Bytes encode(const Hash& anchor, const Hash& genesis, const Hash& tip, const HdWalletAddress& change,
    Amount fee, HdWalletState issued, const Transaction& tx, std::optional<ReplacedPayment> replaced = std::nullopt);
} // namespace cupid::wallet_submission
