// Copyright (c) 2026 The CupidCoin developers. Distributed under the MIT license.
#pragma once
#include "cupid/node.hpp"
#include <chrono>

namespace cupid {
/** Local work allowances for one sync call, shared by every page and connection. */
struct SyncLimits {
    std::size_t max_blocks = 256;
    std::size_t max_bytes = 134'217'728;
    std::chrono::milliseconds max_duration{30'000};
};

enum class SyncStop { complete, block_limit, byte_limit, time_limit };

struct SyncResult {
    std::size_t new_blocks = 0;
    /** Reserved frame bytes in both directions, including headers and handshakes.
     * A payload admitted by a valid header is charged even if a later timeout
     * interrupts its transfer. This is not a count of bytes received on the wire.
     */
    std::size_t charged_bytes = 0;
    SyncStop stop = SyncStop::complete;
};

/**
 * Serve IPv4 loopback peers, with one header page or relay per connection.
 * A zero connection limit keeps serving until the process stops.
 */
void serve(Node& node, std::uint16_t port, std::size_t max_connections = 0);
/**
 * Validate header pages and fetch unknown bodies from a loopback peer.
 * Limits bound unknown body requests, reserved frame bytes, and elapsed time.
 * Time limits interrupt socket waits and are checked between validation units;
 * a validation or durable commit already in progress may finish after expiry.
 * Zero allowances perform no peer work, checked in time, block, then byte order.
 * Negative or unrepresentable durations are errors. Malformed peer data and
 * ordinary transport, consensus, and storage failures remain errors.
 * Accepted blocks survive a limit stop, interruption, or process restart; call
 * again to resume. Completion means reaching this peer's reported tip and
 * sending DONE within the allowances, not agreement with the entire network.
 */
SyncResult sync_peer(Node& node, std::uint16_t port, SyncLimits limits = {});
/** Submit a signed transaction to a loopback peer and verify its acknowledgment. */
Hash relay_transaction(const Transaction& tx, std::uint16_t port);
} // namespace cupid
