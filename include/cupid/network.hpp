// Copyright (c) 2026 The CupidCoin developers. Distributed under the MIT license.
#pragma once
#include "cupid/endpoint.hpp"
#include "cupid/node.hpp"
#include <chrono>
#include <exception>
#include <functional>
#include <memory>
#include <optional>
#include <variant>
#include <vector>

namespace cupid {
/** Local work allowances for one sync call, shared by every page and connection. */
struct SyncLimits {
    std::size_t max_blocks = 256;
    std::size_t max_bytes = 134'217'728;
    std::chrono::milliseconds max_duration{30'000};
    /** Opt into bounded staging in one-shot sync_peer calls. At most eight
     * fully received bodies (256 KiB encoded) form one validation unit,
     * with a 500 ms collection window starting at the first retained body.
     * Repeated multi-peer runtime passes retain immediate acceptance.
     */
    bool stage_losing_forks = false;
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
    /** Shared accept syscall allowance across both listeners in a rolling second.
     * Failed and refused attempts consume credit as well. */
    std::size_t max_accepts_per_second = 128;
};

/**
 * Serve bounded concurrent sessions on one numeric endpoint on the calling thread.
 * IPv6 listeners explicitly use IPV6_V6ONLY. A wildcard binds only that family;
 * a loopback bind admits only loopback peers. Non-loopback binds admit unicast
 * peers of that family. Concurrent sessions on non-loopback listeners have a
 * per-prefix limit (IPv4 /24, IPv6 /48) of floor(max_peers / 2), clamped to
 * 1..8. Each source address can use up to four slots within that limit.
 * Scoped/link-local IPv6 endpoints are unsupported.
 * The caller must serialize all access to Node. A running validation or storage operation
 * is not preempted by a deadline. Only successful byte transfers renew idle time.
 * Each connection serves one header page, transaction or historical body request,
 * or up to 16 historical requests with the archive session extension.
 * Buffer-credit exhaustion closes that connection before admitting its next
 * payload or response; an ACK is prepared before submitting a transaction.
 * Other peers keep their credits.
 * Both listener families share a rolling accept-attempt allowance. Exhausting it
 * pauses new accepts without pausing existing sessions or outbound work.
 * max_connections counts every accepted socket, including rejected connections.
 * After a finite count, admitted peers drain through completion or their deadlines.
 * Zero keeps accepting until the process stops. Peer and both accept limits must be 1..1024,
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
 * With staged losing forks, fully received queued bodies are validated before
 * returning on a limit or peer failure. This admitted unit may finish after
 * the deadline. Abrupt process exit can discard unaccepted queued bodies.
 */
SyncResult sync_peer(Node& node, const PeerEndpoint& endpoint, SyncLimits limits = {});
/** Legacy port-only calls connect to 127.0.0.1; port zero remains invalid. */
SyncResult sync_peer(Node& node, std::uint16_t port, SyncLimits limits = {});

struct HistoricalBodyResult {
    /** Exact canonical bytes matching the local validated entry's checksum.
     * Empty on a limit stop or an explicit peer unavailability response. */
    std::optional<Bytes> body;
    std::size_t charged_bytes = 0;
    SyncStop stop = SyncStop::complete;
};

/** Request one already validated block by ID, independent of header pages.
 * The caller owns the Node exclusively for this call, as with one-shot sync;
 * do not call from a running peer runtime or while holding a storage transaction.
 * Only locally known IDs can be authenticated. A complete empty result means
 * the peer explicitly reported that ID unavailable. An older peer's rejection,
 * invalid data, or transport error throws Error. SyncLimits applies to the
 * entire connection; zero allowances perform no peer work. The staging option
 * has no effect on this single-body exchange. No state is changed.
 */
HistoricalBodyResult fetch_historical_body(const Node& node, const PeerEndpoint& endpoint,
                                           const Hash& id, SyncLimits limits = {});

struct PeerBodyRecoveryReport {
    std::uint64_t restored_bodies = 0;
    std::size_t charged_bytes = 0;
};

/** Recover every body omission in a stopped v5 or v6 store from explicit numeric peers.
 * All connections share one request, byte and time budget. Candidates are
 * staged on local disk before the repair transaction starts. That transaction
 * matches the current accepted identities and validates all local history.
 * Reindex mode also rebuilds derived state from that replay. */
PeerBodyRecoveryReport restore_omissions_from_peers(const std::filesystem::path& directory,
    const ConsensusParams& params, std::span<const PeerEndpoint> peers, SyncLimits limits = {},
    HistoryRecoveryMode mode = HistoryRecoveryMode::verify);

struct PeerBranchRecoveryReport {
    BranchRestoreReport branch;
    std::size_t charged_bytes = 0;
};

/** Rebuild missing nodes in a stopped chainstate from explicitly selected peers.
 * The complete local anchor authenticates each requested body identity and
 * replayed root. Requests share one budget and finish before the primary
 * transaction. This leaves body and undo omissions in place. */
PeerBranchRecoveryReport restore_branch_from_peers(const std::filesystem::path& directory,
    const ConsensusParams& params, const RestartAnchor& anchor, const Hash& ancestor, const Hash& target,
    std::span<const PeerEndpoint> peers, SyncLimits limits = {});

/** Submit a signed transaction to a numeric unicast peer and verify its
 * acknowledgment. Require the selected parameters before opening a socket;
 * transaction bytes cannot select the peer network or genesis.
 */
Hash relay_transaction(const Transaction& tx, const PeerEndpoint& endpoint,
                       const ConsensusParams& params = {});
/** Legacy port-only calls connect to 127.0.0.1; port zero remains invalid. */
Hash relay_transaction(const Transaction& tx, std::uint16_t port);

/** Owned configuration for the single-owner test runtime. */
struct RunOptions {
    std::vector<PeerEndpoint> listen;
    std::vector<PeerEndpoint> connect;
    /** max_peers and inbound source limits apply as in serve; max_buffer_bytes covers both directions.
     * Each effective outbound slot retains a fixed entitlement before the
     * remaining frame credit becomes available to inbound sessions. Sync,
     * historical recovery, discovery and relay share the outbound slots. With configured routes
     * and at least two slots, learned routes can occupy at most all but one.
     * With at least two slots, historical recovery can occupy at most all but one.
     * Learned routes also share one active slot per reporting or destination address group.
     */
    ServeLimits service;
    SyncLimits sync;
    std::size_t max_outbound = 2;
    std::chrono::milliseconds refresh_interval{30'000};
    std::chrono::milliseconds limit_interval{250};
    std::chrono::milliseconds retry_initial{1'000};
    std::chrono::milliseconds retry_max{60'000};
    /** Opt-in authenticated local Unix RPC on the same Node owner. */
    bool local_rpc = false;
    /** Opt-in Unix mining operations with a single operator-selected reward owner. */
    std::optional<Hash> mining_owner;
    /** Opt into solicited discovery. Only this unprivileged port can be learned. */
    std::optional<std::uint16_t> discovery_port;
    /** Explicit public locators for our listeners, at most one per family. */
    std::vector<PeerEndpoint> advertise;
    /** Persist successfully used learned routes as fallible, network-bound restart hints. */
    bool remember_discovered = false;
    /** Offer accepted active blocks to destinations after their first complete sync. */
    bool announce_blocks = false;
    /** Explicit subset of connect used exclusively for pull synchronization.
     * These peers do not participate in discovery, unsolicited offers or caches. */
    std::vector<PeerEndpoint> sync_only;
};

/** Validate without opening Node or sockets. There may be at most one listener
 * per family and 64 distinct unicast destinations, with an endpoint or local mining.
 * Outbound slots must be 1..64. Repeated sync allowances and all intervals are
 * positive; retry_initial must not exceed retry_max. Credit and deadline
 * arithmetic must be representable. Invalid options throw Error. allow_empty
 * is for preliminary CLI validation before loading a local peer cache; the
 * resolved options must pass validation again before opening sockets. A run
 * with learned peer persistence can also start from eligible cached routes.
 */
void validate_run_options(const RunOptions& options, bool allow_empty = false);

/** One owned completed pass or recoverable peer failure, with its original type.
 * A failed pass has no successful SyncResult. Blocks accepted before the failure
 * remain durable; a later pending-file error can follow an accepted block.
 */
struct PeerSyncOutcome {
    PeerEndpoint endpoint;
    std::variant<SyncResult, std::exception_ptr> outcome;
    /** Learned peers do not become configured peers when a pass completes. */
    bool learned = false;
    /** A manually selected pull-only route must not be persisted as a relay peer. */
    bool sync_only = false;
};

/** Callbacks run on the owner without a live SQL scope. They must return
 * promptly and must not reenter Node or networking. They may request stop;
 * exceptions propagate and close the runtime.
 */
struct RunCallbacks {
    /** Called once after every listener binds, before accepts or outbound dials. */
    std::function<void()> ready;
    /** Called synchronously after a pass closes, with an owned outcome. */
    std::function<void(PeerSyncOutcome)> sync_finished;
    /** An optional learned-cache failure disables its use for this run. */
    std::function<void(std::string_view)> discovery_cache_error{};
};

/** Sticky stop notification with an owned nonblocking wake pipe. It has one
 * consumer: do not use it in concurrent run_peers calls. It must outlive run_peers
 * and every caller of request_stop. No Node access occurs here.
 */
class RunControl {
public:
    RunControl();
    ~RunControl();
    RunControl(const RunControl&) = delete;
    RunControl& operator=(const RunControl&) = delete;
    /** Safe from another thread while this object remains alive. */
    void request_stop() const noexcept;
    /** Observe and latch stop on the single run owner. */
    bool stop_requested() noexcept;
    /** Borrowed descriptor for a POSIX signal handler's wake write only.
     * Block the relevant signals while installing/removing the handler and
     * publishing/clearing its descriptor. Restore handlers before destruction.
     * The handler writes one byte, retries EINTR, accepts EAGAIN as already
     * notified, and preserves errno; it must not call C++ stop_source, allocate,
     * print, close descriptors, or access Node. Do not close or read this fd.
     */
    int signal_write_fd() const noexcept;
private:
    struct Impl;
    std::unique_ptr<Impl> impl_;
    friend void run_peers(Node&, RunOptions, RunControl&, RunCallbacks);
};

/** Run coordinated listeners and repeated outbound passes on the calling thread.
 * The caller gives this function exclusive Node access until it returns. Options
 * and callbacks are owned for the call. No CoinView or SQL scope crosses a wait.
 * Outbound passes share one active body request per hash. Waiting for another
 * pass consumes no body allowance and retains the original deadlines; failure
 * releases ownership so another pass can retry. Each pass keeps page order.
 * Explicit IPv6 listeners stay V6ONLY; no DNS or family fallback is performed.
 * Transport/validation Errors close the affected pass and reach sync_finished;
 * poisoned Node state, allocation failures and callback failures stop the owner
 * and propagate. Shutdown also propagates an unreported Node failure retained
 * by a session. Other already-completed outcomes may be dispatched on stop,
 * without retries; partial passes never fabricate success. A stop wakes idle
 * polling, finishes an executing Node unit,
 * closes peers, and returns. A previously requested stop performs no socket work.
 * Durability and one-shot sync budget semantics are unchanged. Optional
 * solicited discovery shares outbound slots and preserves manual bootstrap peers.
 * Opt-in local RPC has its own one-connection transport bound and shares the
 * sole synchronous Node owner, without blocking socket waits.
 * Pending transactions are offered to configured outbound peers using the
 * existing TX/ACK protocol. Acknowledgements suppress repeat offers to that
 * endpoint for five minutes unless a reconnect or selected-chain reorg
 * invalidates the observation. Relay failure does not undo local admission.
 */
void run_peers(Node& node, RunOptions options, RunControl& control,
               RunCallbacks callbacks = {});
} // namespace cupid
