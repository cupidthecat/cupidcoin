// Copyright (c) 2026 The CupidCoin developers. Distributed under the MIT license.
#pragma once
#include "cupid/endpoint.hpp"

namespace cupid::transport {
using AddressGroup = std::array<Byte, 7>;

/** IPv4 /24 or IPv6 /48, with normalized families kept separate. */
AddressGroup address_group(const PeerEndpoint& endpoint) noexcept;
/** Conservative public-address policy for automatic dials, independent of manual endpoints. */
bool discoverable(const PeerEndpoint& endpoint, std::uint16_t port) noexcept;
Bytes encode_peers(std::span<const PeerEndpoint> peers);
/** Reject invalid record shapes before returning any candidates. Then filter by dial policy. */
std::vector<PeerEndpoint> decode_peers(std::span<const Byte> payload, std::uint16_t port);
} // namespace cupid::transport
