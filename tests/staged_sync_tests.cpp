// Copyright (c) 2026 The CupidCoin developers. Distributed under the MIT license.
#include "branch_support.hpp"
#include "network_runtime_support.hpp"
#include "network_runtime_storage.hpp"
#include <iostream>

namespace {
using namespace branch_test;
namespace net = runtime_test;
using namespace std::chrono_literals;

SyncLimits staging() {
    SyncLimits limits;
    limits.stage_losing_forks = true;
    return limits;
}

void selected(Node& node, const Forks& fixture) {
    for (const auto* block : {&fixture.funding, &fixture.a2, &fixture.a3, &fixture.a4})
        require(node.accept_block(*block).tip_changed, "establish selected branch");
    node.submit(fixture.t);
}

std::vector<Block> remote(const Forks& fixture) {
    return {fixture.funding, fixture.b2, fixture.b3, fixture.b4, fixture.b5};
}

void offer(int socket, const Hash& anchor, std::span<const Block> blocks) {
    net::server_hello(socket, params);
    const auto locator = net::request_locator(socket);
    net::require(std::ranges::find(locator, anchor) != locator.end(), "offered anchor was in locator");
    net::send_all(socket, net::frame(net::HEADERS, net::page(anchor, blocks)));
}

void send_requested(int socket, const Block& block) {
    net::require(net::get_hash(net::expect(socket, net::GETBLOCK)) == id(block), "request follows page order");
    net::send_all(socket, net::frame(net::BLOCK, encode_block(block)));
}

struct Commits {
    sqlite3* database;
    std::array<std::size_t, 64> sizes{};
    std::size_t count = 0, current = 0, coins = 0, history = 0;
    explicit Commits(sqlite3* db) : database(db) {
        require(sqlite3_trace_v2(database, SQLITE_TRACE_STMT, trace, this) == SQLITE_OK,
                "trace actual block writes and commit groups");
    }
    ~Commits() { stop(); }
    void stop() noexcept {
        if (database) sqlite3_trace_v2(database, 0, nullptr, nullptr);
        database = nullptr;
    }
    static int trace(unsigned, void* context, void* statement, void*) noexcept {
        auto& self = *static_cast<Commits*>(context);
        const auto* sql = sqlite3_sql(static_cast<sqlite3_stmt*>(statement));
        if (!sql) return 0;
        const std::string_view query(sql);
        if (query.starts_with("INSERT INTO blocks(")) ++self.current;
        else if (query == "COMMIT") {
            if (self.count < self.sizes.size()) self.sizes[self.count++] = self.current;
            self.current = 0;
        } else if (query == "ROLLBACK") self.current = 0;
        else if (query == "SELECT outpoint,value,checksum FROM coins WHERE outpoint=?1") ++self.coins;
        else if (query == "SELECT id FROM transaction_ids WHERE id=?1") ++self.history;
        return 0;
    }
    std::size_t total() const {
        std::size_t result = 0;
        for (std::size_t i = 0; i < count; ++i) result += sizes[i];
        return result;
    }
    bool batched() const {
        return std::ranges::any_of(sizes, [](std::size_t size) { return size > 1; });
    }
};

void check_pending(Node& node, const Forks& fixture, bool winner) {
    require(node.chain().tip() == id(winner ? fixture.b5 : fixture.a4) &&
            node.chain().ledger() == fixture.states.at(node.chain().tip()),
            "selected ledger matches the independently specified branch");
    if (winner) pending_is(node.pending(), {transaction_id(fixture.t), transaction_id(fixture.s)});
    else pending_is(node.pending(), {transaction_id(fixture.t)});
}

void success_and_winner(const std::filesystem::path& path, const Forks& fixture,
                        ChainstateMode mode = ChainstateMode::normal) {
    ConnectionCapture capture;
    Node node(path, params, mode);
    selected(node, fixture);
    const auto chain = remote(fixture);
    net::Listener peer("127.0.0.1");
    net::Threads threads([] {});
    threads.add([&] {
        auto socket = peer.accept();
        offer(socket.get(), id(fixture.funding), std::span(chain).subspan(1));
        send_requested(socket.get(), fixture.b2);
        // A complete body can wait for the next response, but the database
        // writer must never span that socket wait.
        net::require(net::get_hash(net::expect(socket.get(), net::GETBLOCK)) == id(fixture.b3),
                     "next losing body requested");
        {
            Database external(path);
            external.execute("BEGIN IMMEDIATE");
            external.execute("ROLLBACK");
        }
        net::send_all(socket.get(), net::frame(net::BLOCK, encode_block(fixture.b3)));
        send_requested(socket.get(), fixture.b4);
        send_requested(socket.get(), fixture.b5);
        net::require(net::expect(socket.get(), net::DONE).empty(), "complete pass sends DONE");
    });
    Commits trace(capture.get());
    const auto result = sync_peer(node, peer.named(), staging());
    trace.stop();
    threads.finish();
    require(result.stop == SyncStop::complete && result.new_blocks == 4 && trace.total() == 4 &&
            trace.batched() && trace.sizes[trace.count - 1] == 1,
            "real TCP sync batches losing bodies but commits winning body normally");
    check_pending(node, fixture, true);
    require_closed(capture.get());
    node.verify();
    if (node.persistent_branches()) {
        Database db(path);
        require(db.scalar("SELECT count(*) FROM branch_roots") == 8,
                "wire staging and ordinary winner both publish authenticated roots");
    }
}

enum class Interruption { disconnect, invalid_tail, block_limit, time_limit, byte_limit };

void prefix_and_resume(const std::filesystem::path& path, const Forks& fixture, Interruption mode) {
    auto limits = staging();
    if (mode == Interruption::block_limit) limits.max_blocks = 2;
    if (mode == Interruption::time_limit) limits.max_duration = 1500ms;
    // Compute the exact one-shot locator from this four-block selected chain.
    // HELLO twice, GETHEADERS, HEADERS, two complete body exchanges, then a
    // third GETBLOCK with insufficient credit for the response header.
    const auto chain = remote(fixture);
    const auto page_bytes = net::page(id(fixture.funding), std::span(chain).subspan(1)).size();
    if (mode == Interruption::byte_limit) {
        limits.max_bytes = 2 * (net::FRAME_BYTES + net::hello(params).size()) +
            net::FRAME_BYTES + 4 + 5 * net::HASH_BYTES + net::FRAME_BYTES + page_bytes +
            2 * (2 * net::FRAME_BYTES + net::HASH_BYTES) +
            encode_block(fixture.b2).size() + encode_block(fixture.b3).size() +
            net::FRAME_BYTES + net::HASH_BYTES;
    }
    {
        ConnectionCapture capture;
        Node node(path, params);
        selected(node, fixture);
        const auto pending_file = read_file(path / "mempool.dat", MAX_MEMPOOL_BYTES);
        net::Listener peer("127.0.0.1");
        net::Threads threads([] {});
        threads.add([&] {
            auto socket = peer.accept();
            if (mode == Interruption::invalid_tail)
                offer(socket.get(), id(fixture.funding), std::span(chain).subspan(1, 3));
            else offer(socket.get(), id(fixture.funding), std::span(chain).subspan(1));
            send_requested(socket.get(), fixture.b2);
            send_requested(socket.get(), fixture.b3);
            if (mode == Interruption::block_limit) {
                net::require(!net::receive_or_close(socket.get()), "block limit requests no third body");
                return;
            }
            net::require(net::get_hash(net::expect(socket.get(), net::GETBLOCK)) == id(fixture.b4),
                         "third body request is exact");
            if (mode == Interruption::disconnect) return;
            if (mode == Interruption::invalid_tail) {
                auto invalid = fixture.b4;
                invalid.transactions.front().outputs.front().owner.front() ^= 1;
                net::send_all(socket.get(), net::frame(net::BLOCK, encode_block(invalid)));
            }
            net::require(!net::receive_or_close(socket.get()), "failure or allowance closes without DONE");
        });
        if (mode == Interruption::disconnect)
            rejects("disconnect after complete prefix remains an error", [&] {
                (void)sync_peer(node, peer.named(), limits);
            }, "truncated peer frame");
        else if (mode == Interruption::invalid_tail) {
            bool rejected = false;
            try { (void)sync_peer(node, peer.named(), limits); }
            catch (const ConsensusViolation& error) {
                rejected = std::string_view(error.what()).find("commitment") != std::string_view::npos;
            }
            require(rejected, "typed invalid tail rejects through ordinary block validation");
        } else {
            const auto result = sync_peer(node, peer.named(), limits);
            const auto reason = mode == Interruption::block_limit ? SyncStop::block_limit :
                mode == Interruption::byte_limit ? SyncStop::byte_limit : SyncStop::time_limit;
            require(result.stop == reason && result.new_blocks == 2 &&
                    result.charged_bytes <= limits.max_bytes,
                    "allowance stop commits the admitted complete prefix without overcharging");
        }
        threads.finish();
        require(node.chain().contains(id(fixture.b2)) && node.chain().contains(id(fixture.b3)) &&
                !node.chain().contains(id(fixture.b4)) && !node.chain().contains(id(fixture.b5)),
                "valid prefix survives without accepting invalid or missing tail");
        check_pending(node, fixture, false);
        require(read_file(path / "mempool.dat", MAX_MEMPOOL_BYTES) == pending_file,
                "losing prefix does not rewrite pending policy");
        require_closed(capture.get());
    }
    Node reopened(path, params);
    net::Listener peer("127.0.0.1");
    net::Threads threads([] {});
    threads.add([&] {
        auto socket = peer.accept();
        const auto served = net::serve_chain_page(socket.get(), params, chain);
        net::require(served.done && served.requested == std::vector<Hash>{id(fixture.b4), id(fixture.b5)},
                     "resume requests only the missing suffix");
    });
    const auto result = sync_peer(reopened, peer.named(), staging());
    threads.finish();
    require(result.stop == SyncStop::complete && result.new_blocks == 2, "resume completes suffix");
    check_pending(reopened, fixture, true);
    reopened.verify();
}

void operational_failure(const std::filesystem::path& path, const Forks& fixture, bool read_failure) {
    ConnectionCapture capture;
    Node node(path, params);
    selected(node, fixture);
    const auto chain = remote(fixture);
    const Snapshot before(node);
    net::Listener peer("127.0.0.1");
    net::Threads threads([] {});
    threads.add([&] {
        auto socket = peer.accept();
        offer(socket.get(), id(fixture.funding), std::span(chain).subspan(1, 3));
        send_requested(socket.get(), fixture.b2);
        send_requested(socket.get(), fixture.b3);
        send_requested(socket.get(), fixture.b4);
        net::require(!net::receive_or_close(socket.get()), "operational failure closes without success");
    });
    net::SqlFault fault(capture.get(), read_failure ? net::SqlFailure::read_once : net::SqlFailure::insert_once);
    if (read_failure)
        operational_rejection("staged persistent read failure retains operational type", [&] {
            (void)sync_peer(node, peer.named(), staging());
        });
    else rejects("staged INSERT failure is not a consensus decline", [&] {
        (void)sync_peer(node, peer.named(), staging());
    });
    threads.finish();
    require(fault.failures == 1, "one reached SQL fault is not retried");
    before.unchanged(node.chain(), node.pending(), path, id(fixture.b2));
    require(!node.chain().contains(id(fixture.b3)) && !node.chain().contains(id(fixture.b4)),
            "operational failure cannot publish staged prefix by fallback");
    require_closed(capture.get());
}

void acknowledgement_failure(const std::filesystem::path& path, const Forks& fixture, bool committed) {
    const auto chain = remote(fixture);
    {
        ConnectionCapture capture;
        Node node(path, params);
        selected(node, fixture);
        const auto& held = node.chain();
        const auto& pending = node.pending();
        const Snapshot before(node);
        net::Listener peer("127.0.0.1");
        net::Threads threads([] {});
        threads.add([&] {
            auto socket = peer.accept();
            offer(socket.get(), id(fixture.funding), std::span(chain).subspan(1, 3));
            send_requested(socket.get(), fixture.b2);
            send_requested(socket.get(), fixture.b3);
            send_requested(socket.get(), fixture.b4);
            net::require(!net::receive_or_close(socket.get()), "commit failure closes without success");
        });
        net::AckFault fault(capture.get(), committed ? net::AckAction::error_after_commit : net::AckAction::veto);
        rejects("ambiguous batch acknowledgement remains an error", [&] {
            (void)sync_peer(node, peer.named(), staging());
        });
        threads.finish();
        require(fault.calls == 1, "commit boundary reached once, without retry");
        before.unchanged(held, pending, path, id(fixture.b2));
        rejects("ambiguous batch requires reopening", [&] { (void)node.chain(); }, "reopen");
        require_closed(capture.get());
        Database database(path);
        require(database.tip() == id(fixture.a4) &&
                database.scalar("SELECT count(*) FROM blocks") == (committed ? 7 : 4),
                "durable acknowledgement failure leaves all or none");
    }
    Node reopened(path, params);
    for (const auto* block : {&fixture.b2, &fixture.b3, &fixture.b4})
        require(reopened.chain().contains(id(*block)) == committed, "reopen recovers exact batch outcome");
    check_pending(reopened, fixture, false);
}

void bounded_bodies(const std::filesystem::path& path, const KeyPair& alice, const Hash& recipient) {
    ConnectionCapture capture;
    Node node(path, params);
    const auto funding = candidate(node.chain().tip_header(), alice.owner(), 1, {}, 0,
                                   std::vector<Amount>(MAX_OUTPUTS, 10'000));
    node.accept_block(funding);
    for (unsigned i = 0; i < 6; ++i)
        node.accept_block(candidate(node.chain().tip_header(), alice.owner(), 1));
    const auto old_tip = node.chain().tip();
    std::vector<Block> blocks;
    auto parent = funding.header;
    std::uint32_t output = 0;
    const auto& reward = funding.transactions.front();
    for (const unsigned count : {30U, 30U, 60U}) {
        std::vector<Transaction> transactions;
        for (unsigned i = 0; i < count; ++i, ++output)
            transactions.push_back(spend(point(reward, output), coin(reward, 1, output), alice, recipient, 100));
        blocks.push_back(candidate(parent, recipient, 2, std::move(transactions), count * 100));
        parent = blocks.back().header;
    }
    blocks.push_back(candidate(parent, recipient, 2));
    constexpr std::size_t cap = 256 * 1024;
    require(encode_block(blocks[0]).size() < cap && encode_block(blocks[1]).size() < cap &&
            encode_block(blocks[0]).size() + encode_block(blocks[1]).size() > cap &&
            encode_block(blocks[2]).size() > cap, "fixture reaches aggregate and single-body queue limits");
    net::Listener peer("127.0.0.1");
    net::Threads threads([] {});
    threads.add([&] {
        auto socket = peer.accept();
        offer(socket.get(), id(funding), blocks);
        for (const auto& block : blocks) send_requested(socket.get(), block);
        net::require(net::expect(socket.get(), net::DONE).empty(), "large bodies retain ordinary protocol");
    });
    Commits trace(capture.get());
    const auto result = sync_peer(node, peer.named(), staging());
    trace.stop();
    threads.finish();
    require(result.stop == SyncStop::complete && result.new_blocks == blocks.size() &&
            trace.count == blocks.size() && trace.total() == blocks.size() && !trace.batched() &&
            node.chain().tip() == old_tip,
            "encoded-byte cap flushes the prefix and imports oversized bodies individually");
    require_closed(capture.get());
    node.verify();
}

void repeated_keeps_immediate(const std::filesystem::path& path, const Forks& fixture) {
    Node node(path, params);
    selected(node, fixture);
    net::Listener peer("127.0.0.1");
    RunControl control;
    net::Threads threads([&] { control.request_stop(); });
    threads.add([&] {
        auto socket = peer.accept();
        const std::array blocks{fixture.b2, fixture.b3};
        offer(socket.get(), id(fixture.funding), blocks);
        send_requested(socket.get(), fixture.b2);
        net::require(net::get_hash(net::expect(socket.get(), net::GETBLOCK)) == id(fixture.b3),
                     "repeated session proceeds to next request");
        Database external(path);
        net::require(external.scalar("SELECT count(*) FROM blocks") == 5,
                     "repeated pass commits each body before acquiring the next shared claim");
        control.request_stop();
        net::require(!net::receive_or_close(socket.get()), "stop closes pending repeated request");
    });
    RunOptions options;
    options.connect = {peer.named()};
    options.sync = staging();
    run_peers(node, options, control);
    threads.finish();
    require(node.chain().contains(id(fixture.b2)) && !node.chain().contains(id(fixture.b3)),
            "shutdown retains accepted prefix even when one-shot flag is set");
    check_pending(node, fixture, false);
}

void known_body_fallback(const std::filesystem::path& path, const Forks& fixture) {
    Node node(path, params);
    selected(node, fixture);
    node.accept_block(fixture.b2);
    auto wrong_body = fixture.b2;
    wrong_body.transactions.front().outputs.front().owner.front() ^= 1;
    const std::array proposed{wrong_body, fixture.b3};
    const Snapshot before(node);
    require(node.try_accept_losing_batch(proposed) == 0, "known header declines staged acceptance");
    rejects("ordinary fallback checks canonical identity of known body", [&] {
        for (const auto& block : proposed) node.accept_block(block);
    }, "different body");
    before.unchanged(node.chain(), node.pending(), path, id(fixture.b3));
}

void wire_work(const std::filesystem::path& base, const Hash& owner) {
    std::vector<Block> active, side;
    auto left = genesis_block(params).header;
    auto right = left;
    const auto genesis = block_id(left);
    const std::vector<Amount> outputs(MAX_OUTPUTS, 1);
    for (unsigned i = 0; i < net::PAGE_COUNT; ++i) {
        active.push_back(candidate(left, owner, 1, {}, 0, outputs));
        side.push_back(candidate(right, owner, 2, {}, 0, outputs));
        left = active.back().header;
        right = side.back().header;
    }
    std::optional<std::size_t> ordinary_reads, ordinary_commits, ordinary_bytes;
    for (const bool stage : {false, true}) {
        ConnectionCapture capture;
        Node node(base / (stage ? "staged" : "ordinary"), params);
        for (const auto& block : active) node.accept_block(block);
        const auto old_tip = node.chain().tip();
        const auto old_ledger = node.chain().ledger();
        net::Listener peer("127.0.0.1");
        net::Threads threads([] {});
        threads.add([&] {
            auto socket = peer.accept();
            offer(socket.get(), genesis, side);
            for (const auto& block : side) send_requested(socket.get(), block);
            net::require(net::expect(socket.get(), net::DONE).empty(), "complete competing page");
        });
        SyncLimits limits;
        limits.stage_losing_forks = stage;
        Commits trace(capture.get());
        const auto result = sync_peer(node, peer.named(), limits);
        trace.stop();
        threads.finish();
        require(result.stop == SyncStop::complete && result.new_blocks == side.size() &&
                trace.total() == side.size() && node.chain().tip() == old_tip &&
                node.chain().ledger() == old_ledger, "complete competing page preserves selected state");
        for (const auto& block : side)
            require(node.chain().contains(id(block)), "every competing body is accepted");
        if (stage) {
            require(trace.count < *ordinary_commits && trace.coins + trace.history < *ordinary_reads &&
                    result.charged_bytes == *ordinary_bytes,
                    "actual wire batching reduces durable work without changing wire charges");
            require(*std::ranges::max_element(trace.sizes) <= 8, "actual commit group cannot exceed queue bound");
        } else {
            ordinary_reads = trace.coins + trace.history;
            ordinary_commits = trace.count;
            ordinary_bytes = result.charged_bytes;
            require(trace.count == side.size() && !trace.batched(), "default sync commits each block separately");
        }
        std::cout << "wire work " << (stage ? "staged" : "ordinary") << ": " << trace.coins
                  << " coin reads, " << trace.history << " history reads, " << trace.count
                  << " commits, " << result.charged_bytes << " charged bytes, max group "
                  << *std::ranges::max_element(trace.sizes) << '\n';
        require_closed(capture.get());
        node.verify();
    }
}
} // namespace

int main() {
    try {
        require_crypto();
        TemporaryDirectory temp;
        const auto alice = KeyPair::generate();
        const auto bob = KeyPair::generate();
        const Forks fixture(alice, bob);
        success_and_winner(temp.path / "success", fixture);
        success_and_winner(temp.path / "persistent-success", fixture, ChainstateMode::persistent_branches);
        prefix_and_resume(temp.path / "disconnect", fixture, Interruption::disconnect);
        prefix_and_resume(temp.path / "invalid-tail", fixture, Interruption::invalid_tail);
        prefix_and_resume(temp.path / "block-limit", fixture, Interruption::block_limit);
        prefix_and_resume(temp.path / "byte-limit", fixture, Interruption::byte_limit);
        prefix_and_resume(temp.path / "time-limit", fixture, Interruption::time_limit);
        operational_failure(temp.path / "read", fixture, true);
        operational_failure(temp.path / "write", fixture, false);
        acknowledgement_failure(temp.path / "veto", fixture, false);
        acknowledgement_failure(temp.path / "wal", fixture, true);
        bounded_bodies(temp.path / "bounded", alice, bob.owner());
        repeated_keeps_immediate(temp.path / "repeated", fixture);
        known_body_fallback(temp.path / "known-body", fixture);
        wire_work(temp.path / "wire-work", alice.owner());
        std::cout << "staged sync: " << checks + net::checks.load() << " checks passed\n";
        return 0;
    } catch (const std::exception& error) {
        std::cerr << error.what() << '\n';
        return 1;
    }
}
