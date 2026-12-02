// Copyright (c) 2026 The CupidCoin developers. Distributed under the MIT license.
#pragma once
#include "cupid/node.hpp"

namespace cupid {
/**
 * Serve IPv4 loopback peers, with one header page or relay per connection.
 * A zero connection limit keeps serving until the process stops.
 */
void serve(Node& node, std::uint16_t port, std::size_t max_connections = 0);
/**
 * Validate header pages and fetch unknown bodies from a loopback peer.
 * Accepted blocks remain available after an interrupted sync or process restart.
 * @return The number of previously unknown blocks accepted from the peer.
 */
std::size_t sync_peer(Node& node, std::uint16_t port);
/** Submit a signed transaction to a loopback peer and verify its acknowledgment. */
Hash relay_transaction(const Transaction& tx, std::uint16_t port);
} // namespace cupid
