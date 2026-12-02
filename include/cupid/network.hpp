// Copyright (c) 2026 The CupidCoin developers. Distributed under the MIT license.
#pragma once
#include "cupid/endpoint.hpp"
#include "cupid/node.hpp"
#include <chrono>

namespace cupid {
/** Local work allowances for one sync call, shared by every page and connection. */
struct SyncLimits {
    std::size_t max_blocks = 256;
    std::size_t max_bytes = 134'217'728;
    std::chrono::milliseconds max_duration{30'000};
};

/** Check duration/deadline representability without opening a node or socket. */
void validate_sync_limits(const SyncLimits& limits);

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

/** Local inbound policy; these limits do not alter consensus or wire messages. */
struct ServeLimits {
    std::size_t max_peers = 16;
    /** Two frame headers per peer and reserved/allocated payload bytes. Bounded
     * peer/allocator metadata, kernel buffers and one synchronous dispatch's temporary
     * decoding, encoding and checksum data are separate from this allowance.
     * Body replies reserve MAX_BLOCK_BYTES before disk reads, then release unused credit.
     */
    std::size_t max_buffer_bytes = 16'777'216;
    std::size_t max_accepts_per_round = 4;
    /** Combined received/sent bytes per peer per polling round. Each peer also
     * gets at most 16 I/O attempts and one complete request dispatch per round.
     */
    std::size_t max_io_bytes_per_peer = 65'536;
    std::chrono::milliseconds idle_timeout{5'000};
    std::chrono::milliseconds max_lifetime{60'000};
};

/**
 * Serve bounded concurrent sessions on one numeric endpoint on the calling thread.
 * IPv6 listeners explicitly use IPV6_V6ONLY. A wildcard binds only that family;
 * a loopback bind admits only loopback peers. Non-loopback binds admit unicast
 * peers of that family. Scoped/link-local IPv6 endpoints are unsupported.
 * The caller must serialize all access to Node. A running validation or storage operation
 * is not preempted by a deadline. Only successful byte transfers renew idle time.
 * Each connection serves one header page or transaction. Buffer-credit exhaustion
 * closes that connection before admitting its next payload or response; an ACK
 * is prepared before submitting a transaction. Other peers keep their credits.
 * max_connections counts every accepted socket, including rejected connections.
 * After a finite count, admitted peers drain through completion or their deadlines.
 * Zero keeps accepting until the process stops. Peer/accept limits must be 1..1024,
 * buffer bytes at least 58, and the I/O quantum 1..MAX_BLOCK_BYTES+29. Durations must
 * be positive and representable as steady-clock deadlines; invalid limits throw.
 */
void serve(Node& node, const PeerEndpoint& endpoint, std::size_t max_connections = 0,
           ServeLimits limits = {});
/** Legacy port-only calls bind 127.0.0.1; port zero remains invalid. */
void serve(Node& node, std::uint16_t port, std::size_t max_connections = 0,
           ServeLimits limits = {});
/**
 * Validate header pages and fetch unknown bodies from a numeric unicast peer.
 * No DNS lookup or address-family fallback occurs. Wildcards are rejected even
 * when a zero allowance would otherwise suppress network work.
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
SyncResult sync_peer(Node& node, const PeerEndpoint& endpoint, SyncLimits limits = {});
/** Legacy port-only calls connect to 127.0.0.1; port zero remains invalid. */
SyncResult sync_peer(Node& node, std::uint16_t port, SyncLimits limits = {});
/** Submit a signed transaction to a numeric unicast peer and verify its acknowledgment. */
Hash relay_transaction(const Transaction& tx, const PeerEndpoint& endpoint);
/** Legacy port-only calls connect to 127.0.0.1; port zero remains invalid. */
Hash relay_transaction(const Transaction& tx, std::uint16_t port);
} // namespace cupid
