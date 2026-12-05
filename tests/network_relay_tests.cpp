// Copyright (c) 2026 The CupidCoin developers. Distributed under the MIT license.
#include "network_runtime_support.hpp"
#include "cupid/local_rpc.hpp"
#include <future>

namespace {
using namespace runtime_test;
const auto params = parameters();

/** The thread owns its Node from construction through shutdown. Tests use
 * only the public RPC and network interfaces while the service is running. */
class Service {
public:
    Service(const std::filesystem::path& directory, RunOptions configuration)
        : thread_([this, directory, configuration = std::move(configuration)]() mutable {
            try {
                Node node(directory, params);
                RunCallbacks callbacks;
                callbacks.ready = [this] { ready_.set_value(); };
                callbacks.sync_finished = [this](PeerSyncOutcome outcome) {
                    if (std::holds_alternative<std::exception_ptr>(outcome.outcome))
                        failures.fetch_add(1, std::memory_order_relaxed);
                };
                run_peers(node, std::move(configuration), control_, std::move(callbacks));
            } catch (...) {
                failure_ = std::current_exception();
                try { ready_.set_exception(failure_); } catch (...) {}
            }
        }) {
        try {
            auto ready = ready_.get_future();
            if (ready.wait_for(5s) != std::future_status::ready)
                throw Error("relay fixture runtime did not start");
            ready.get();
        } catch (...) {
            control_.request_stop();
            thread_.join();
            throw;
        }
    }
    ~Service() { control_.request_stop(); if (thread_.joinable()) thread_.join(); }
    void stop() {
        control_.request_stop();
        if (thread_.joinable()) thread_.join();
        if (failure_) std::rethrow_exception(failure_);
    }
    std::atomic<unsigned> failures{0};
private:
    RunControl control_;
    std::promise<void> ready_;
    std::exception_ptr failure_;
    std::thread thread_;
};

/** A wire-v2 peer that answers sync, first sends a wrong but checksummed ACK,
 * then stalls mid-ACK, and finally acknowledges. It counts actual offers. */
class ProbePeer {
public:
    ProbePeer(const Hash& anchor, const Hash& observed, bool sync_only = false)
        : anchor_(anchor), observed_(observed), sync_only_(sync_only), thread_([this](std::stop_token stop) {
            try {
                while (!stop.stop_requested()) {
                    pollfd fd{listener_.get(), POLLIN, 0};
                    const auto ready = ::poll(&fd, 1, 25);
                    if (ready < 0 && errno == EINTR) continue;
                    if (ready < 0) throw Error("relay probe poll failed");
                    if (ready == 0) continue;
                    const auto connection = listener_.accept();
                    server_hello(connection.get(), params);
                    const auto message = receive(connection.get());
                    if (message.type == GETHEADERS) {
                        require(message.payload.size() >= 4 + HASH_BYTES, "probe received a valid locator");
                        auto locator = std::span<const Byte>(message.payload).subspan(4);
                        if (sync_only_) {
                            bool offered = false;
                            for (; locator.size() >= HASH_BYTES; locator = locator.subspan(HASH_BYTES))
                                if (get_hash(locator.first(HASH_BYTES)) == anchor_) offered = true;
                            require(offered, "pull-only probe received its earlier chain anchor");
                        } else require(get_hash(locator.first(HASH_BYTES)) == anchor_,
                                       "probe received the common selected tip");
                        send_all(connection.get(), frame(HEADERS, page(anchor_, {})));
                        require(expect(connection.get(), DONE).empty(), "probe sync completed");
                        syncs.fetch_add(1, std::memory_order_relaxed);
                    } else {
                        require(!sync_only_, "pull-only peer must receive no outbound discovery or offers");
                        require(message.type == TX, "probe received a relay transaction");
                        const auto tx = decode_transaction(message.payload);
                        const auto identifier = transaction_id(tx);
                        if (identifier == observed_) {
                            const auto attempt = offers.fetch_add(1, std::memory_order_relaxed) + 1;
                            if (attempt == 1) {
                                send_all(connection.get(), frame(ACK, Hash{}));
                                continue;
                            }
                            if (attempt == 2) {
                                const auto ack = frame(ACK, identifier);
                                send_all(connection.get(), std::span<const Byte>(ack).first(1));
                                stalled.set();
                                // No further bytes: the runtime must expire the
                                // stalled frame without waiting on this peer.
                                require(!receive_or_close(connection.get()), "stalled relay was closed");
                                expired.set();
                                continue;
                            }
                            acknowledged.set();
                        }
                        send_all(connection.get(), frame(ACK, identifier));
                    }
                }
            } catch (...) {
                if (!stop.stop_requested()) failure_ = std::current_exception();
            }
        }) {}
    ~ProbePeer() { thread_.request_stop(); if (thread_.joinable()) thread_.join(); }
    PeerEndpoint endpoint() const { return listener_.named(); }
    void stop() {
        thread_.request_stop();
        if (thread_.joinable()) thread_.join();
        if (failure_) std::rethrow_exception(failure_);
    }
    std::atomic<unsigned> offers{0};
    std::atomic<unsigned> syncs{0};
    Event stalled, expired, acknowledged;
private:
    Listener listener_{"127.0.0.1"};
    Hash anchor_, observed_;
    bool sync_only_;
    std::exception_ptr failure_;
    std::jthread thread_;
};

RunOptions configuration(const PeerEndpoint& listener, std::vector<PeerEndpoint> peers) {
    auto result = options();
    result.listen = {listener};
    result.connect = std::move(peers);
    result.local_rpc = true;
    result.refresh_interval = 500ms;
    result.retry_initial = 100ms;
    result.retry_max = 500ms;
    result.service.idle_timeout = 2s;
    result.service.max_lifetime = 5s;
    return result;
}

std::set<Hash> pending(const LocalRpcClient& client, const WatchOwners& owners) {
    std::set<Hash> result;
    for (const auto& entry : client.watch_pending(owners).entries)
        require(result.insert(entry.txid).second, "pending query returns unique transaction IDs");
    return result;
}

void wait_pending(const LocalRpcClient& client, const WatchOwners& owners,
                  const std::set<Hash>& expected, Clock::time_point end = Clock::now() + 8s) {
    require(until([&] { return pending(client, owners) == expected; }, end),
            "peer received exactly the expected validated pending transactions");
}

void seed(const std::filesystem::path& directory, std::span<const Block> blocks) {
    Node node(directory, params);
    for (const auto& candidate : blocks)
        node.accept_block(candidate);
}

void exercise_sync_only(const std::filesystem::path& root) {
    const auto owner = KeyPair::generate();
    const auto recipient = KeyPair::generate().owner();
    const auto first = block(genesis_block(params).header, owner.owner(), params, 1);
    const auto second = block(first.header, recipient, params, 2);
    const auto tx = payment(first, owner, recipient, 1000);
    const auto identifier = transaction_id(tx);
    const auto source = root / "pull-source", target = root / "pull-target";
    seed(source, std::array{first, second});
    seed(target, std::array{first});
    ProbePeer probe(id(first), identifier, true);
    Listener source_port("127.0.0.1"), target_port("127.0.0.1");
    const auto source_endpoint = source_port.named(), target_endpoint = target_port.named();
    auto source_config = configuration(source_endpoint, {});
    auto target_config = configuration(target_endpoint, {source_endpoint, probe.endpoint()});
    target_config.sync_only = target_config.connect;
    target_config.discovery_port = 39454;
    target_config.announce_blocks = true;
    source_port.close();
    Service source_service(source, source_config);
    target_port.close();
    Service target_service(target, target_config);
    const LocalRpcClient client(target), source_client(source);
    require(until([&] { return client.info().tip == id(second); }, Clock::now() + 8s),
            "a pull-only route imports and selects a valid new block");
    require(client.submit(tx, identifier) == identifier, "locally admitted payment remains available");
    const auto completed = probe.syncs.load();
    require(until([&] { return probe.syncs.load() >= completed + 3; }, Clock::now() + 8s),
            "behind pull-only probe completes repeated synchronization without any extra exchange");
    require(source_client.info().pending_count == 0 && client.info().pending_count == 1,
            "pull-only routes never receive the local pending transaction");
    require(target_service.failures.load() == 0, "pull-only routes continue normal sync without failures");
    target_service.stop();
    source_service.stop();
    probe.stop();
    Node reopened(target, params);
    reopened.verify();
    require(reopened.chain().tip() == id(second), "pull-only progress survives restart");
}

void exercise(const std::filesystem::path& root) {
    const auto alice = KeyPair::generate(), bob = KeyPair::generate(), carol = KeyPair::generate();
    const auto recipient = KeyPair::generate().owner();
    const auto miner = KeyPair::generate().owner();
    const WatchOwners owners(std::array{alice.owner(), bob.owner(), carol.owner(), recipient});
    const auto genesis = genesis_block(params);
    const auto first = block(genesis.header, alice.owner(), params, 1);
    const auto second = block(first.header, bob.owner(), params, 2);
    const auto third = block(second.header, carol.owner(), params, 3);
    const std::array common{first, second, third};
    const auto one = payment(first, alice, recipient, 1000);
    const auto conflict = payment(first, alice, miner, 2000);
    const auto two = payment(second, bob, recipient, 2000);
    const auto three = payment(third, carol, recipient, 3000);
    const auto one_id = transaction_id(one), two_id = transaction_id(two), three_id = transaction_id(three);
    const auto a = root / "a", b = root / "b", c = root / "c";
    for (const auto& directory : {a, b, c}) seed(directory, common);
    Listener a_port("127.0.0.1"), b_port("127.0.0.1"), c_port("127.0.0.1");
    const auto a_endpoint = a_port.named(), b_endpoint = b_port.named(), c_endpoint = c_port.named();
    const LocalRpcClient ac(a), bc(b), cc(c);
    {
        // The probe must choose its port while all three node ports are
        // reserved. Releasing them first lets the kernel reuse one here.
        ProbePeer probe(id(third), one_id);
        const auto a_config = configuration(a_endpoint, {b_endpoint, probe.endpoint()});
        const auto b_config = configuration(b_endpoint, {c_endpoint});
        const auto c_config = configuration(c_endpoint, {a_endpoint});
        b_port.close();
        auto bs = std::make_unique<Service>(b, b_config);
        c_port.close();
        Service cs(c, c_config);
        a_port.close();
        Service as(a, a_config);
        require(ac.submit(one, one_id) == one_id, "RPC admission succeeds independently of gossip");
        wait_pending(bc, owners, {one_id});
        wait_pending(cc, owners, {one_id});
        require(probe.stalled.wait(Clock::now() + 8s), "wrong ACK was retried rather than recorded as success");
        require(ac.info().pending_count == 1, "slow relay leaves local RPC available");
        // B receives a regular TCP transaction, and its configured outbound
        // peer C forwards it back to A. No second Node is opened for submission.
        require(relay_transaction(two, b_endpoint) == two_id, "remote TCP admission succeeds");
        wait_pending(cc, owners, {one_id, two_id});
        wait_pending(ac, owners, {one_id, two_id});
        require(!probe.expired.is_set(), "TCP propagation completed while the slow relay remained open");
        require(probe.expired.wait(Clock::now() + 5s), "slow ACK reached its idle deadline");
        require(probe.acknowledged.wait(Clock::now() + 8s), "expired attempt was retried");
        require(ac.submit(one, one_id) == one_id, "duplicate RPC submission remains idempotent");
        rejects([&] { ac.submit(conflict, transaction_id(conflict)); });
        rejects([&] { relay_transaction(conflict, b_endpoint); });
        wait_pending(bc, owners, {one_id, two_id});
        wait_pending(cc, owners, {one_id, two_id});
        std::this_thread::sleep_for(1s); // several sync and retry rounds
        require(probe.offers.load() == 3, "exact ACK suppresses duplicate offers across sync passes");

        const auto failures = as.failures.load();
        bs->stop();
        bs.reset();
        require(until([&] { return as.failures.load() > failures; }, Clock::now() + 5s),
                "sender observed a disconnected configured peer");
        require(ac.submit(three, three_id) == three_id, "unreachable peer cannot undo RPC admission");
        wait_pending(ac, owners, {one_id, two_id, three_id});
        require(pending(cc, owners) == std::set<Hash>{one_id, two_id},
                "a directed peer does not pull transactions from its sync source");
        bs = std::make_unique<Service>(b, b_config);
        wait_pending(bc, owners, {one_id, two_id, three_id});
        wait_pending(cc, owners, {one_id, two_id, three_id});
        probe.stop();
        bs->stop(); cs.stop(); as.stop();
    }
    require(!std::filesystem::exists(a / LOCAL_RPC_SOCKET) &&
            !std::filesystem::exists(b / LOCAL_RPC_SOCKET) &&
            !std::filesystem::exists(c / LOCAL_RPC_SOCKET), "shutdown released RPC socket lifetimes");
    for (const auto& directory : {a, b, c}) {
        Node reopened(directory, params);
        require(reopened.pending().size() == 3, "restart reloads independently persisted pending state");
    }

    // Confirm all transactions on A, then start two empty-pool peers on a
    // competing longer branch. A recovers its disconnected payments through
    // the existing Node reorg path and offers them to these new peers.
    const auto confirmed = block(third.header, miner, params, 4, {one, two, three}, 6000);
    const auto fork_four = block(third.header, miner, params, 14);
    const auto fork_five = block(fork_four.header, miner, params, 15);
    {
        Node old(a, params);
        old.accept_block(confirmed);
        require(old.pending().empty(), "confirmation removes pending relay candidates");
    }
    const auto fresh_b = root / "fresh-b", fresh_c = root / "fresh-c";
    const std::array branch{first, second, third, fork_four, fork_five};
    seed(fresh_b, branch); seed(fresh_c, branch);
    {
        Listener fresh_a_port("127.0.0.1"), fresh_b_port("127.0.0.1"), fresh_c_port("127.0.0.1");
        const auto fresh_a = fresh_a_port.named(), fresh_b_endpoint = fresh_b_port.named();
        const auto fresh_c_endpoint = fresh_c_port.named();
        fresh_b_port.close();
        Service bs(fresh_b, configuration(fresh_b_endpoint, {fresh_c_endpoint}));
        fresh_c_port.close();
        Service cs(fresh_c, configuration(fresh_c_endpoint, {fresh_a}));
        fresh_a_port.close();
        Service as(a, configuration(fresh_a, {fresh_b_endpoint}));
        const LocalRpcClient fresh_bc(fresh_b), fresh_cc(fresh_c);
        require(until([&] { return ac.info().tip == id(fork_five); }, Clock::now() + 8s),
                "outbound TCP sync selected the winning branch");
        const std::set<Hash> expected{one_id, two_id, three_id};
        wait_pending(ac, owners, expected);
        wait_pending(fresh_bc, owners, expected);
        wait_pending(fresh_cc, owners, expected);
        as.stop(); bs.stop(); cs.stop();
    }
}
} // namespace

int main() {
    try {
        persistent_test::TemporaryDirectory temporary;
        exercise(temporary.path);
        exercise_sync_only(temporary.path);
        std::cout << checks.load() << " runtime transaction relay checks passed\n";
        return 0;
    } catch (const std::exception& error) {
        std::cerr << error.what() << '\n';
        return 1;
    }
}
