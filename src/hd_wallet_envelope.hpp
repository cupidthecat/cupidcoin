// Copyright (c) 2026 The CupidCoin developers. Distributed under the MIT license.
#pragma once
#include "cupid/wallet_derivation.hpp"

namespace cupid::hd_wallet_envelope {
inline constexpr std::size_t payload_bytes = REGTEST_WALLET_ROOT_BYTES + 8;
inline constexpr std::size_t file_bytes = 40 + payload_bytes + 16;

/** Internal CHD v1 envelope. Plaintext storage is owned and erased by the caller. */
Bytes seal(std::span<const Byte, payload_bytes> payload, std::span<const Byte> passphrase);
void open(std::span<const Byte> ciphertext, std::span<const Byte> passphrase,
          std::span<Byte, payload_bytes + 1> plaintext);
} // namespace cupid::hd_wallet_envelope
