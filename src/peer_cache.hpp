// Copyright (c) 2026 The CupidCoin developers. Distributed under the MIT license.
#pragma once
#include "cupid/endpoint.hpp"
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
