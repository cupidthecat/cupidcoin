// Copyright (c) 2026 The CupidCoin developers. Distributed under the MIT license.
#pragma once
#include "cupid/endpoint.hpp"
#include "peer_discovery.hpp"
#include <filesystem>

namespace cupid {
/** Local, opt-in cache of endpoints that completed synchronization.
 * The caller holds the node's data-directory lock for the cache lifetime.
 * No endpoint received through the wire protocol is admitted here.
 */
class PeerCache {
public:
    PeerCache(std::filesystem::path path, std::uint32_t network, const Hash& genesis);
    /** Explicit peers retain priority; fill remaining slots from the cache. */
    void append_to(std::vector<PeerEndpoint>& peers) const;
    /** Persist a new endpoint once. At capacity, replace the oldest admission.
     * Publication errors propagate; a repeated successful pass does not write.
     */
    void remember(const PeerEndpoint& endpoint);
private:
    std::filesystem::path path_;
    std::uint32_t network_;
    Hash genesis_;
    std::vector<PeerEndpoint> peers_;
};
} // namespace cupid

namespace cupid::transport {
inline constexpr std::uint64_t LEARNED_CACHE_LIFETIME = 24 * 60 * 60;

struct LearnedPeerRecord {
    PeerEndpoint endpoint;
    AddressGroup reported_by;
    /** Local Unix timestamp of a completed synchronization pass. */
    std::uint64_t confirmed_at;
    bool operator==(const LearnedPeerRecord&) const = default;
};

/** Advisory restart hints, separate from the configured-peer cache. The Node
 * directory lock serializes access. A corrupt snapshot is rejected as a unit.
 */
class LearnedPeerCache {
public:
    LearnedPeerCache(std::filesystem::path path, std::uint32_t network, const Hash& genesis,
                     std::uint16_t discovery_port, std::uint64_t now);
    std::span<const LearnedPeerRecord> records() const noexcept { return records_; }
    /** Store a completed pass atomically. A successful recent observation of
     * the same route is coalesced for five minutes. */
    void remember(const PeerEndpoint& endpoint, const AddressGroup& source, std::uint64_t now);
private:
    std::filesystem::path path_;
    std::uint32_t network_;
    Hash genesis_;
    std::uint16_t port_;
    std::vector<LearnedPeerRecord> records_;
};
} // namespace cupid::transport
