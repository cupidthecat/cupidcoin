// Copyright (c) 2026 The CupidCoin developers. Distributed under the MIT license.
#pragma once
#include "cupid/endpoint.hpp"
#include <optional>

namespace cupid::transport {
using AddressGroup = std::array<Byte, 7>;
inline constexpr std::size_t MAX_LEARNED_PEERS = 32;
inline constexpr std::size_t MAX_FROM_REPORTER = 4;
inline constexpr std::size_t PEER_RECORD_BYTES = 19;
using PeerRecord = std::array<Byte, PEER_RECORD_BYTES>;

/** IPv4 /24 or IPv6 /48, with normalized families kept separate. */
AddressGroup address_group(const PeerEndpoint& endpoint) noexcept;
/** Conservative public-address policy for automatic dials, independent of manual endpoints. */
bool discoverable(const PeerEndpoint& endpoint, std::uint16_t port) noexcept;
/** Canonical numeric endpoint record shared by the wire exchange and peer caches. */
PeerRecord encode_peer_record(const PeerEndpoint& endpoint) noexcept;
/** Reject invalid encodings and filter endpoints excluded by automatic dial policy. */
std::optional<PeerEndpoint> decode_discovered_peer(std::span<const Byte> record, std::uint16_t port);
Bytes encode_peers(std::span<const PeerEndpoint> peers);
/** Reject invalid record shapes before returning any candidates. Then filter by dial policy. */
std::vector<PeerEndpoint> decode_peers(std::span<const Byte> payload, std::uint16_t port);
} // namespace cupid::transport
