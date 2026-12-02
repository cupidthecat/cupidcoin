// Copyright (c) 2026 The CupidCoin developers. Distributed under the MIT license.
#pragma once
#include "cupid/node.hpp"

namespace cupid {
// Development transport: IPv4 loopback only, one header page or relay per connection.
// max_connections == 0 keeps serving until the process is stopped.
void serve(Node& node, std::uint16_t port, std::size_t max_connections = 0);
// Downloads the peer's active chain in pages. Previously accepted blocks are reused.
// Returns the number of previously unknown blocks accepted from the peer.
std::size_t sync_peer(Node& node, std::uint16_t port);
Hash relay_transaction(const Transaction& tx, std::uint16_t port);
} // namespace cupid
