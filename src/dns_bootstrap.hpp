// Copyright (c) 2026 The CupidCoin developers. Distributed under the MIT license.
#pragma once
#include "cupid/endpoint.hpp"

namespace cupid::transport {
inline constexpr std::size_t MAX_DNS_SEED_RESULTS = 16;
inline constexpr std::size_t MAX_DNS_SEED_RECORDS = 256;

/** Resolve one explicitly selected testnet-v1 DNS seed to numeric public peers.
 * Keep one endpoint per discovery prefix and alternate families when available.
 * This is a blocking system resolver call for a standalone command. Never call
 * it from the node owner loop. No socket connection or Node access occurs here.
 */
std::vector<PeerEndpoint> resolve_dns_seed(std::uint32_t network, std::string_view seed);
} // namespace cupid::transport
