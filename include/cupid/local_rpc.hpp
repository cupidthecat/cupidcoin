// Copyright (c) 2026 The CupidCoin developers. Distributed under the MIT license.
#pragma once
#include "cupid/node.hpp"
#include "cupid/fee_estimate.hpp"
#include <chrono>
#include <memory>

namespace cupid {
inline constexpr char LOCAL_RPC_SOCKET[] = "local-rpc.sock";
inline constexpr std::chrono::milliseconds LOCAL_RPC_TIMEOUT{5000};
inline constexpr std::chrono::milliseconds LOCAL_RPC_COLLECTION_TIMEOUT{300000};
inline constexpr std::size_t MAX_LOCAL_RPC_REQUEST = MAX_TX_BYTES + 2 + 2 * Hash{}.size() + sizeof(Amount);
inline constexpr std::size_t MAX_LOCAL_RPC_REPLY = MAX_PAYMENT_REQUEST_BYTES + 3;
/** Independent, deliberately finite limits for operation 10. */
inline constexpr std::size_t MAX_LOCAL_RPC_PAYMENT_OWNERS = 1024;
inline constexpr std::size_t MAX_LOCAL_RPC_PAYMENT_COIN_ROWS = 8192;
inline constexpr std::size_t MAX_LOCAL_RPC_PAYMENT_PARENT_BLOCKS = 16;
inline constexpr std::chrono::milliseconds LOCAL_RPC_PAYMENT_WORK_TIMEOUT{500};
/** Fixed, disjoint work units for the coordinated mining interface. */
inline constexpr std::uint64_t LOCAL_MINING_RANGE_NONCES = std::uint64_t{1} << 20;

struct LocalMiningRange {
    BlockHeader header;
    Hash epoch;
    std::uint64_t first;
    std::uint64_t count;
};

struct LocalRpcInfo {
    Hash tip;
    std::uint64_t tip_height;
    std::uint64_t pending_count;
};

/** Standalone same-UID Linux RPC service owning one Node and its directory lock.
 * Construct, service and destroy on the same thread. No TCP or wallet secrets.
 * Existing socket names are never removed on startup, including stale sockets.
 */
class LocalRpcServer {
public:
    explicit LocalRpcServer(const std::filesystem::path& directory, ConsensusParams params = {},
                            std::chrono::milliseconds timeout = LOCAL_RPC_TIMEOUT);
    ~LocalRpcServer();
    LocalRpcServer(const LocalRpcServer&) = delete;
    LocalRpcServer& operator=(const LocalRpcServer&) = delete;
    /** Accept and handle at most one connection serially. Return false on idle
     * timeout; malformed or unauthenticated peers are disconnected. Stop by
     * ceasing calls and destroying the server. Node work is synchronous and
     * cannot be preempted by an I/O timeout.
     */
    bool serve_one(std::chrono::milliseconds wait = std::chrono::milliseconds{100});
private:
    struct Impl;
    std::unique_ptr<Impl> impl_;
};

/** Same-UID Linux client. Each request opens one authenticated connection;
 * the deadline spans connection, request and reply. No automatic retry of a
 * submission: a transport error may mean its acceptance was not acknowledged.
 */
class LocalRpcClient {
public:
    explicit LocalRpcClient(std::filesystem::path directory,
                            std::chrono::milliseconds timeout = LOCAL_RPC_TIMEOUT);
    /** Use network- and genesis-bound wallet requests with named non-regtest profiles. */
    LocalRpcClient(std::filesystem::path directory, const ConsensusParams& params,
                   std::chrono::milliseconds timeout = LOCAL_RPC_TIMEOUT);
    std::uint32_t network() const { return network_; }
    LocalRpcInfo info() const;
    /** Collect the running node's enabled private indexes. Work pauses the
     * serialized node owner. The finite client deadline does not cancel work;
     * an interrupted reply can follow a completed private-file commit. */
    PrivateIndexCollectionReport collect_private_indexes(
        std::chrono::milliseconds timeout = LOCAL_RPC_COLLECTION_TIMEOUT) const;
    TransactionObservation transaction_status(const Hash& id) const;
    PaymentObservation payment_status(const Transaction& tx) const;
    WatchBalance watch_balance(const WatchOwners& owners) const;
    PendingHistory watch_pending(const WatchOwners& owners) const;
    WatchUtxoPage watch_utxos(const WatchOwners& owners, std::uint64_t count,
                             std::optional<WatchUtxoCursor> cursor = std::nullopt) const;
    /** Throws BlockBodyUnavailable with the required ID if a selected body is omitted. */
    WatchHistoryPage watch_history(const WatchOwners& owners, std::uint64_t first, std::uint64_t count,
                                  std::optional<Hash> expected_tip = std::nullopt) const;
    /** Scan 1..MAX_HISTORY_BLOCKS selected bodies for first receipts at the
     * exact tip. Throws BlockBodyUnavailable for required omitted bodies. */
    OwnerFirstReceipts watch_first_receipts(const WatchOwners& owners, std::uint64_t first,
                                           std::uint64_t count, const Hash& expected_tip) const;
    PaymentRequest prepare_payment(const Hash& owner, const Hash& recipient,
                                   Amount amount, Amount fee) const;
    /** Prepare a multi-owner request and independently check its authenticated
     * previous outputs, recipient, fee and designated change before returning. */
    PaymentRequest prepare_payment(const WatchOwners& owners, const Hash& change_owner,
                                   const Hash& recipient, Amount amount, Amount fee) const;
    /** Prepare using a finite public manifest and a mandatory selected tip.
     * Owners may be supplied in any order but must be distinct and nonzero.
     * The server checks the tip before selection and rejects budget exhaustion.
     * The client verifies the returned tip, manifest, parent hashes, input
     * membership and exact intent. No inputs are reserved. */
    PaymentRequest prepare_payment_batches(std::span<const Hash> owners, const Hash& expected_tip,
        const Hash& change_owner, const Hash& recipient, Amount amount, Amount fee) const;
    /** Same bounded manifest and tip checks as explicit-fee preparation.
     * Independently verify that the authenticated fee exactly equals the
     * rounded quote at the requested atomic-unit rate per framed kB. */
    PaymentRequest prepare_payment_batches_at_rate(std::span<const Hash> owners, const Hash& expected_tip,
        const Hash& change_owner, const Hash& recipient, Amount amount, Amount rate_per_kb) const;
    /** Recompute the complete economical policy from authenticated parents
     * before exposing an unsigned request to the wallet. */
    PaymentRequest prepare_payment_batches_economical(std::span<const Hash> owners, const Hash& expected_tip,
        const Hash& change_owner, const Hash& recipient, Amount amount, const EconomicalPaymentPolicy& policy) const;
    /** Historical fee observation at the selected tip. Throws BlockBodyUnavailable
     * if a selected body in the requested range is omitted. */
    FeeObservation fee_observe(std::uint64_t blocks = MAX_FEE_OBSERVATION_BLOCKS,
                               std::optional<Hash> expected_tip = std::nullopt) const;
    /** Query the local admission-to-confirmation estimator at the exact target. */
    ConfirmationFeeEstimate fee_estimate(std::uint64_t target,
                                         std::optional<Hash> expected_tip = std::nullopt) const;
    /** Expected base transaction ID is mandatory and checked again by the server.
     * Node independently validates the supplied complete signed transaction.
     */
    Hash submit(const Transaction& tx, const Hash& expected_txid) const;
    /** Explicitly authorize one replacement by reviewed old/new IDs and absolute fee. */
    Hash replace_pending(const Hash& old_id, const Transaction& tx, const Hash& expected_id, Amount expected_fee) const;
    /** Fetch the original pending payment as a version-three unsigned
     * request and verify its base ID and parents. Throws BlockBodyUnavailable
     * when a required parent block is omitted. */
    PaymentRequest pending_payment_request(const Hash& id) const;
    /** Fetch the retained nonce-zero job from a mining-only node. Both
     * operations bind the selected network and genesis. A stale submission
     * returns nullopt. Invalid proof or transport failure throws. */
    BlockHeader mining_header(std::uint32_t network, const Hash& genesis) const;
    /** Fetch the complete retained nonce-zero block, including its coinbase
     * and ordered transaction witnesses. The caller must review the payout
     * and independently establish parent validity before mining. */
    Block mining_template(std::uint32_t network, const Hash& genesis) const;
    std::optional<Hash> submit_mining_proof(const BlockHeader& solved, const Hash& genesis) const;
    /** Allocate a fresh nonce interval for the retained job. A lost reply may
     * consume the range; intervals are never reissued during a node run. */
    LocalMiningRange allocate_mining_range(std::uint32_t network, const Hash& genesis) const;
    /** Submit a full-target proof within an allocated range. Returns nullopt
     * for a stale job or epoch; malformed or unissued ranges are rejected.
     * Authentication remains the local same-UID socket boundary. */
    std::optional<Hash> submit_mining_range_proof(const BlockHeader& solved, const Hash& genesis,
                                                 const Hash& epoch, std::uint64_t first) const;
private:
    PaymentRequest prepare_manifest(std::span<const Hash> owners, const Hash& expected_tip,
        const Hash& change_owner, const Hash& recipient, Amount amount, Amount fee_or_rate,
        bool rate_based, const EconomicalPaymentPolicy* policy = nullptr) const;
    Bytes exchange(Byte operation, std::span<const Byte> body) const;
    Bytes exchange(Byte operation, std::span<const Byte> body,
                   std::chrono::milliseconds timeout) const;
    std::filesystem::path directory_;
    std::chrono::milliseconds timeout_;
    std::uint32_t network_ = REGTEST_NETWORK;
    std::optional<Hash> genesis_;
};
} // namespace cupid
