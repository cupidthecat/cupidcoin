// Copyright (c) 2026 The CupidCoin developers. Distributed under the MIT license.
#pragma once
#include "cupid/types.hpp"
#include <string_view>

namespace cupid {
/** A numeric TCP address and nonzero port, independent of native socket layout.
 * IPv4-mapped IPv6 is stored as IPv4. Multicast, limited broadcast, and IPv6
 * link-local/scoped addresses are unsupported. Wildcards are valid for binding.
 */
class PeerEndpoint {
public:
    enum class Family { ipv4, ipv6 };

    /** Parse IPv4:PORT or [IPv6]:PORT without DNS or service-name resolution. */
    static PeerEndpoint parse(std::string_view text);
    /** Construct the IPv4 loopback endpoint used by legacy port-only calls. */
    static PeerEndpoint loopback(std::uint16_t port);
    /** Validate and copy 4 or 16 network-order bytes, normalizing mapped IPv4. */
    static PeerEndpoint from_bytes(Family family, std::span<const Byte> bytes,
                                   std::uint16_t port);

    Family family() const noexcept { return family_; }
    std::uint16_t port() const noexcept { return port_; }
    std::span<const Byte> address_bytes() const noexcept;
    bool is_loopback() const noexcept;
    bool is_unspecified() const noexcept;
    /** Reject a wildcard before any outbound network or filesystem work. */
    void require_peer() const;
    /** Format normalized IPv4 or bracketed IPv6, followed by its decimal port. */
    std::string to_string() const;
    bool operator==(const PeerEndpoint&) const = default;

private:
    PeerEndpoint(Family family, const std::array<Byte, 16>& bytes, std::uint16_t port)
        : family_(family), bytes_(bytes), port_(port) {}

    Family family_;
    std::array<Byte, 16> bytes_;
    std::uint16_t port_;
};
} // namespace cupid
