// Copyright (c) 2026 The CupidCoin developers. Distributed under the MIT license.
#pragma once
#include "cupid/wallet_derivation.hpp"

namespace cupid::hd_wallet_envelope {
inline constexpr std::size_t payload_bytes = REGTEST_WALLET_ROOT_BYTES + 8;
inline constexpr std::size_t file_bytes = 40 + payload_bytes + 16;
inline constexpr std::size_t private_payload_bytes = payload_bytes + 1;
inline constexpr std::size_t max_file_bytes = 40 + private_payload_bytes + 16;

/** Exact payload size for the caller-selected envelope; never infer the profile from file bytes. */
inline std::size_t payload_size(std::uint32_t network) {
    if (network == REGTEST_NETWORK) return payload_bytes;
    if (supports_wallet_issuance_suspension(network)) return private_payload_bytes;
    throw Error("unsupported deterministic wallet network");
}
inline std::size_t file_size(std::uint32_t network) { return 40 + payload_size(network) + 16; }

/** Internal test-wallet envelopes. Plaintext storage is owned and erased by the caller. */
Bytes seal(std::span<const Byte> payload, std::span<const Byte> passphrase,
           std::uint32_t network = REGTEST_NETWORK);
void open(std::span<const Byte> ciphertext, std::span<const Byte> passphrase,
          std::span<Byte> plaintext, std::uint32_t network = REGTEST_NETWORK);
} // namespace cupid::hd_wallet_envelope
