// Copyright (c) 2026 The CupidCoin developers. Distributed under the MIT license.
#include "peer_discovery.hpp"
#include "network_wire.hpp"
#include <algorithm>

namespace cupid::transport {
namespace {
constexpr Byte IPV4 = 4, IPV6 = 6;
struct Ipv4Prefix { std::uint32_t address; unsigned bits; };
// Exclude the IANA special-purpose blocks, including globally reachable anycast services.
constexpr Ipv4Prefix excluded[] = {
    {0x00000000, 8}, {0x0a000000, 8}, {0x64400000, 10}, {0x7f000000, 8},
    {0xa9fe0000, 16}, {0xac100000, 12}, {0xc0000000, 24}, {0xc0000200, 24},
    {0xc01fc400, 24}, {0xc034c100, 24}, {0xc0586300, 24}, {0xc0a80000, 16},
    {0xc0af3000, 24}, {0xc6120000, 15}, {0xc6336400, 24}, {0xcb007100, 24},
    {0xe0000000, 3}
};

bool public_address(PeerEndpoint::Family family, std::span<const Byte> bytes) noexcept {
    if (family == PeerEndpoint::Family::ipv4) {
        std::uint32_t address = 0;
        for (const auto byte : bytes) address = (address << 8) | byte;
        return std::ranges::none_of(excluded, [&](const Ipv4Prefix prefix) {
            const auto shift = 32 - prefix.bits;
            return (address >> shift) == (prefix.address >> shift);
        });
    }
    // Require the current global unicast space and exclude special-purpose subranges.
    constexpr std::array<Byte, 6> as112{0x26, 0x20, 0, 0x4f, 0x80, 0};
    return (bytes[0] & 0xe0U) == 0x20U &&
           !(bytes[0] == 0x20 && bytes[1] == 0x01 &&
             (bytes[2] < 2 || (bytes[2] == 0x0d && bytes[3] == 0xb8))) &&
           !(bytes[0] == 0x20 && bytes[1] == 0x02) &&
           !(bytes[0] == 0x3f && bytes[1] == 0xff && bytes[2] < 0x10) &&
           !std::ranges::equal(bytes.first(as112.size()), as112);
}
} // namespace

AddressGroup address_group(const PeerEndpoint& endpoint) noexcept {
    const bool ipv4 = endpoint.family() == PeerEndpoint::Family::ipv4;
    AddressGroup group{};
    group[0] = ipv4 ? IPV4 : IPV6;
    std::ranges::copy(endpoint.address_bytes().first(ipv4 ? 3 : 6), group.begin() + 1);
    return group;
}

bool discoverable(const PeerEndpoint& endpoint, std::uint16_t port) noexcept {
    return port >= 1024 && endpoint.port() == port &&
           public_address(endpoint.family(), endpoint.address_bytes());
}

PeerRecord encode_peer_record(const PeerEndpoint& endpoint) noexcept {
    PeerRecord record{};
    record[0] = endpoint.family() == PeerEndpoint::Family::ipv4 ? IPV4 : IPV6;
    std::ranges::copy(endpoint.address_bytes(), record.begin() + 1);
    record[17] = static_cast<Byte>(endpoint.port());
    record[18] = static_cast<Byte>(endpoint.port() >> 8);
    return record;
}

std::optional<PeerEndpoint> decode_discovered_peer(std::span<const Byte> record, std::uint16_t port) {
    if (record.size() != PEER_RECORD_BYTES) throw Error("invalid peer address length");
    const bool ipv4 = record[0] == IPV4;
    const auto address = record.subspan(1, ipv4 ? 4 : 16);
    constexpr std::array<Byte, 12> mapped{0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0xff, 0xff};
    if ((!ipv4 && record[0] != IPV6) ||
        (ipv4 ? std::ranges::any_of(record.subspan(5, 12), [](Byte b) { return b != 0; })
              : std::ranges::equal(address.first(12), mapped)))
        throw Error("noncanonical peer address record");
    const auto wire_port = static_cast<std::uint16_t>(record[17] | (record[18] << 8));
    if (wire_port == 0) throw Error("zero peer address port");
    const auto family = ipv4 ? PeerEndpoint::Family::ipv4 : PeerEndpoint::Family::ipv6;
    if (wire_port != port || port < 1024 || !public_address(family, address)) return std::nullopt;
    return PeerEndpoint::from_bytes(family, address, wire_port);
}

Bytes encode_peers(std::span<const PeerEndpoint> peers) {
    if (peers.size() > wire::MAX_PEER_RECORDS) throw Error("peer address count exceeds limit");
    Bytes payload;
    payload.reserve(1 + peers.size() * PEER_RECORD_BYTES);
    payload.push_back(static_cast<Byte>(peers.size()));
    for (const auto& peer : peers) {
        const auto record = encode_peer_record(peer);
        payload.insert(payload.end(), record.begin(), record.end());
    }
    return payload;
}

std::vector<PeerEndpoint> decode_peers(std::span<const Byte> payload, std::uint16_t port) {
    if (!wire::valid_message_size(wire::PEERS, payload.size()) ||
        payload.front() != (payload.size() - 1) / PEER_RECORD_BYTES)
        throw Error("invalid peer address count");
    std::vector<PeerEndpoint> peers;
    peers.reserve(payload.front());
    for (std::size_t offset = 1; offset < payload.size(); offset += PEER_RECORD_BYTES) {
        const auto endpoint = decode_discovered_peer(payload.subspan(offset, PEER_RECORD_BYTES), port);
        if (endpoint && std::ranges::find(peers, *endpoint) == peers.end()) peers.push_back(*endpoint);
    }
    return peers;
}
} // namespace cupid::transport
