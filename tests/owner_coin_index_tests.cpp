// Copyright (c) 2026 The CupidCoin developers. Distributed under the MIT license.
#include "../src/owner_coin_index.hpp"
#include "branch_support.hpp"
#include <chrono>
#include <iostream>
#include <utility>

void* operator new(std::size_t size) { return allocation_fault::allocate(size); }
void* operator new[](std::size_t size) { return allocation_fault::allocate(size); }
void* operator new(std::size_t size, const std::nothrow_t&) noexcept {
    try { return allocation_fault::allocate(size); } catch (...) { return nullptr; }
}
void* operator new[](std::size_t size, const std::nothrow_t&) noexcept {
    try { return allocation_fault::allocate(size); } catch (...) { return nullptr; }
}
void operator delete(void* memory) noexcept { std::free(memory); }
void operator delete[](void* memory) noexcept { std::free(memory); }
void operator delete(void* memory, std::size_t) noexcept { std::free(memory); }
void operator delete[](void* memory, std::size_t) noexcept { std::free(memory); }
void operator delete(void* memory, const std::nothrow_t&) noexcept { std::free(memory); }
void operator delete[](void* memory, const std::nothrow_t&) noexcept { std::free(memory); }

namespace {
using namespace branch_test;
using detail::OwnerCoinIndex;

std::array<sqlite3*, 16> workspaces{};
std::size_t workspace_count = 0;
int capture_workspace(sqlite3* db, char**, const sqlite3_api_routines*) {
    const auto* path = sqlite3_db_filename(db, "main");
    if ((!path || !*path) && workspace_count < workspaces.size()) workspaces[workspace_count++] = db;
    return SQLITE_OK;
}
class Capture {
public:
    Capture() {
        require(workspace_count == 0 &&
                sqlite3_auto_extension(reinterpret_cast<void (*)()>(capture_workspace)) == SQLITE_OK,
                "capture owner workspace");
    }
    ~Capture() {
        sqlite3_cancel_auto_extension(reinterpret_cast<void (*)()>(capture_workspace));
        workspaces.fill(nullptr);
        workspace_count = 0;
    }
    sqlite3* get() const {
        for (std::size_t i = 0; i < workspace_count; ++i) {
            sqlite3_stmt* stmt = nullptr;
            const auto status = sqlite3_prepare_v2(workspaces[i],
                "SELECT 1 FROM sqlite_schema WHERE name='owner_nodes'", -1, &stmt, nullptr);
            const bool found = status == SQLITE_OK && sqlite3_step(stmt) == SQLITE_ROW;
            sqlite3_finalize(stmt);
            if (found) return workspaces[i];
        }
        throw Error("owner workspace was not captured");
    }
};
void sql(sqlite3* db, const std::string& command) {
    require(sqlite3_exec(db, command.c_str(), nullptr, nullptr, nullptr) == SQLITE_OK,
            "owner fixture SQL mutation");
}
Hash identifier(std::uint64_t value, Byte domain = 1) {
    Hash result{};
    result.front() = domain;
    for (std::size_t i = 0; i < 8; ++i) result[result.size() - 1 - i] = static_cast<Byte>(value >> (8 * i));
    return result;
}
const auto owner = identifier(0, 0x80), other = identifier(0, 0x01), absent = identifier(1, 0x80);
const auto tip = identifier(1, 0x20), primary = identifier(1, 0x21);
std::pair<OutPoint, Coin> item(std::uint64_t index, const Hash& recipient, std::uint32_t output = 0) {
    return {{identifier(index), output}, {{COIN + index, ML_DSA_65, recipient}, index % 1000 + 1, index % 2 == 0}};
}
void build(OwnerCoinIndex& index, const Utxos& coins) {
    index.build(tip, primary, [&](const auto& consume) {
        for (const auto& [point, coin] : coins) consume(point, coin);
        return coins.size();
    });
}
struct Scan { Utxos coins; std::size_t reads = 0; bool complete = false; };
Scan scan(const OwnerCoinIndex& index, const Hash& selected_tip, const Hash& selected_primary,
          std::size_t count, const Hash& recipient, std::size_t stop = std::numeric_limits<std::size_t>::max(),
          std::size_t budget = std::numeric_limits<std::size_t>::max()) {
    Scan result;
    std::optional<OutPoint> previous;
    result.complete = index.visit(selected_tip, selected_primary, count, recipient,
        [&](const OutPoint& point, const Coin& coin) {
            require(!previous || *previous < point, "owner traversal preserves OutPoint order");
            previous = point;
            require(coin.output.owner == recipient && result.coins.emplace(point, coin).second,
                    "owner traversal has only distinct matching leaves");
            return result.coins.size() < stop;
        }, [&] {
            if (result.reads == budget) throw CoinViewError("caller source budget exhausted");
            ++result.reads;
        });
    return result;
}

void bounded_owner_work() {
    const Utxos wanted{item(0, owner, 0), item(0, owner, MAX_OUTPUTS - 1), item(1, owner)};
    std::size_t exact_reads = 0, absent_reads = 0;
    for (const std::size_t count : {64U, 25'000U}) {
        OwnerCoinIndex index;
        const auto start = std::chrono::steady_clock::now();
        index.build(tip, primary, [&](const auto& consume) {
            for (const auto& [point, coin] : wanted) consume(point, coin);
            for (std::size_t i = wanted.size(); i < count; ++i) {
                const auto [point, coin] = item(i, other);
                consume(point, coin);
            }
            return count;
        });
        const auto stats = index.stats();
        require(stats.coins == count && stats.nodes == 2 * count - 1,
                "startup retains one compact authenticated tree and exact count");
        const auto all = scan(index, tip, primary, count, owner);
        const auto missing = scan(index, tip, primary, count, absent);
        require(all.complete && all.coins == wanted && all.reads == 2 * wanted.size(),
                "fixed owner reads only its five-node subtree and one owner ancestor");
        require(missing.complete && missing.coins.empty() && missing.reads == 2,
                "owner absence is authenticated in exactly two reads");
        if (exact_reads != 0) require(all.reads == exact_reads && missing.reads == absent_reads,
                "unrelated-state growth leaves fixed and absent owner work unchanged");
        exact_reads = all.reads;
        absent_reads = missing.reads;
        const auto page = scan(index, tip, primary, count, owner, 1);
        require(!page.complete && page.coins == Utxos{*wanted.begin()} && page.reads < all.reads,
                "early-stop traversal returns the exact ordered prefix");
        rejects("one short source budget remains a caller exception", [&] {
            (void)scan(index, tip, primary, count, owner, count, all.reads - 1);
        }, "caller source budget");
        require(scan(index, tip, primary, count, owner, count, all.reads).coins == wanted,
                "exact source budget succeeds after an exhausted request");
        rejects("consumer exception does not invalidate authenticated storage", [&] {
            index.visit(tip, primary, count, owner, [](const auto&, const auto&) -> bool {
                throw CoinViewError("caller consumer stopped");
            });
        }, "caller consumer");
        require(scan(index, tip, primary, count, owner).coins == wanted,
                "consumer failure leaves publication usable and unchanged");
        const auto after = index.stats();
        require(stats.cache_bytes <= 2 * 1024 * 1024 && after.cache_bytes <= 2 * 1024 * 1024,
                "owner page cache stays within measured two-MiB allowance");
        if (count > 1000) require(stats.file_bytes > 8 * 1024 * 1024 && stats.cache_writes > 0,
                "large owner index spills beyond its page-cache budget");
        std::cout << "owner index coins=" << count << " nodes=" << stats.nodes
                  << " file_bytes=" << stats.file_bytes << " cache_bytes=" << after.cache_bytes
                  << " owner_reads=" << all.reads << " absent_reads=" << missing.reads
                  << " elapsed_ms=" << std::chrono::duration_cast<std::chrono::milliseconds>(
                         std::chrono::steady_clock::now() - start).count() << '\n';
    }
}

void delta_publication() {
    const auto first = item(0, owner), second = item(1, other);
    const Utxos original{first, second};
    OwnerCoinIndex index;
    build(index, original);
    auto moved = first.second;
    moved.height += 10;
    LedgerDelta fork;
    fork.spent.insert(first);
    fork.created.emplace(first.first, moved);
    const auto next_tip = identifier(2, 0x20), next_primary = identifier(2, 0x21);
    index.prepare(tip, primary, next_tip, next_primary, [&](const auto& apply) { apply(fork, false); });
    require(scan(index, tip, primary, 2, owner).coins == Utxos{first},
            "scratch commit leaves the old owner coin visible until publication");
    rejects("unpublished selected identity is unavailable", [&] {
        (void)scan(index, next_tip, next_primary, 2, owner);
    }, "selected primary root");
    {
        allocation_fault::Scope forbid_allocation(0);
        index.publish();
    }
    require(scan(index, next_tip, next_primary, 2, owner).coins == Utxos{{first.first, moved}},
            "publication updates same-owner same-outpoint fork metadata without allocation");
    const auto third_tip = identifier(3, 0x20), third_primary = identifier(3, 0x21);
    LedgerDelta spent;
    spent.spent.insert(first);
    index.prepare(next_tip, next_primary, third_tip, third_primary, [&](const auto& apply) {
        apply(fork, true);
        apply(spent, false);
    });
    index.publish();
    require(scan(index, third_tip, third_primary, 1, owner).coins.empty() &&
            scan(index, third_tip, third_primary, 1, other).coins == Utxos{second},
            "disconnect then final-owner-coin removal authenticates owner absence");
    LedgerDelta final;
    final.spent.insert(second);
    index.prepare(third_tip, third_primary, tip, primary, [&](const auto& apply) { apply(final, false); });
    index.publish();
    const auto empty = scan(index, tip, primary, 0, owner, 1, 0);
    require(empty.complete && empty.coins.empty() && empty.reads == 0,
            "final global removal produces the authenticated empty root");
}

void delta_preconditions() {
    const auto original = item(0, owner);
    for (const unsigned mutation : {0U, 1U, 2U}) {
        OwnerCoinIndex index;
        build(index, Utxos{original});
        LedgerDelta delta;
        if (mutation == 0) delta.created.insert(original);
        else if (mutation == 1) {
            auto altered = original;
            ++altered.second.height;
            delta.spent.insert(altered);
        } else delta.spent.insert(item(1, owner));
        rejects("delta requires authenticated absence or exact previous value", [&] {
            index.prepare(tip, primary, identifier(2), identifier(3),
                          [&](const auto& apply) { apply(delta, false); });
        });
        rejects("invalid preparation requires rebuilding the derived index", [&] { index.require_usable(); }, "reopen");
    }
    OwnerCoinIndex wrong_count;
    rejects("build requires independent source cardinality", [&] {
        wrong_count.build(tip, primary, [&](const auto& consume) {
            consume(original.first, original.second);
            return 0;
        });
    }, "independently counted");
}

void scratch_corruption() {
    const auto original = item(0, owner), unrelated = item(1, other);
    for (const bool missing : {false, true}) {
        Capture capture;
        OwnerCoinIndex index;
        build(index, Utxos{original, unrelated});
        auto* db = capture.get();
        const std::string leaf = "length(node)=168 AND substr(node,2,48)=" + blob(owner);
        sql(db, missing ? "DELETE FROM owner_nodes WHERE " + leaf :
                         "UPDATE owner_nodes SET node=zeroblob(length(node)) WHERE " + leaf);
        rejects("missing or modified owner leaf is never interpreted as absence", [&] {
            (void)scan(index, tip, primary, 2, owner);
        });
        rejects("scratch corruption closes further owner access", [&] { index.require_usable(); }, "reopen");
    }
    Capture capture;
    OwnerCoinIndex index;
    build(index, Utxos{original});
    const auto extra = item(1, owner);
    Bytes encoded{0};
    encoded.insert(encoded.end(), owner.begin(), owner.end());
    const auto point_bytes = stored_point(extra.first), coin_bytes = stored_coin(extra.second);
    encoded.insert(encoded.end(), point_bytes.begin(), point_bytes.end());
    encoded.insert(encoded.end(), coin_bytes.begin(), coin_bytes.end());
    const auto hash = tagged_hash("CupidCoin/owner-coin-index-node/v1", encoded);
    sql(capture.get(), "INSERT INTO owner_nodes VALUES(" + blob(hash) + "," + blob(encoded) + ")");
    require(scan(index, tip, primary, 1, owner).coins == Utxos{original},
            "well-formed unreferenced scratch leaf cannot add an authenticated coin");
}

Node open_disk(const std::filesystem::path& path, ChainstateMode mode) {
    return Node(path, params, mode, {}, unix_time, {}, true);
}
void seed(const std::filesystem::path& path, const Forks& fixture) {
    Node node(path, params, ChainstateMode::persistent_branches);
    node.accept_block(fixture.funding, now);
}
void live_scratch_failure(const std::filesystem::path& path, const Forks& fixture, const Hash& recipient,
                          bool commit, ChainstateMode mode) {
    seed(path, fixture);
    {
        Capture capture;
        auto node = open_disk(path, mode);
        const auto& held = node.chain();
        const auto before = held.selected_counts();
        const auto& pending = node.pending();
        const auto pending_before = encoded(pending);
        auto* workspace = capture.get();
        bool reached = false;
        const auto deny = +[](void* context, int action, const char* table, const char*, const char*, const char*) {
            if (action == SQLITE_INSERT && table && std::string_view(table) == "owner_nodes") {
                *static_cast<bool*>(context) = true;
                return SQLITE_DENY;
            }
            return SQLITE_OK;
        };
        if (commit) {
            CommitHook hook(workspace, true);
            rejects("scratch commit failure precedes durable primary commit", [&] { node.accept_block(fixture.a2, now); });
            require(hook.calls == 1, "scratch commit veto was reached");
        } else {
            require(sqlite3_set_authorizer(workspace, deny, &reached) == SQLITE_OK, "deny owner preparation write");
            rejects("scratch preparation fails before durable primary commit", [&] { node.accept_block(fixture.a2, now); });
            require(reached, "owner insertion failure reached");
            require(sqlite3_set_authorizer(workspace, nullptr, nullptr) == SQLITE_OK, "remove owner insertion fault");
        }
        require(held.tip() == id(fixture.funding) && held.selected_counts() == before &&
                !held.contains(id(fixture.a2)) && encoded(pending) == pending_before,
                "failed scratch preparation publishes no selected metadata or pending changes");
        rejects("failed scratch connection invalidates node", [&] { (void)node.balance(recipient); }, "reopen");
        Database db(path);
        require(db.scalar("SELECT count(*) FROM blocks") == 1 && db.scalar("SELECT count(*) FROM branch_roots") == 1,
                "scratch failure leaves exact durable prefix");
    }
    auto reopened = open_disk(path, mode);
    require(reopened.balance(recipient) == 50 * COIN && reopened.accept_block(fixture.a2, now).tip_changed,
            "reopen rebuilds owner state from primary and permits retry");
    reopened.verify();
}

void live_damage(const std::filesystem::path& path, const Forks& fixture, const Hash& recipient,
                 ChainstateMode mode) {
    seed(path, fixture);
    {
        Capture capture;
        auto node = open_disk(path, mode);
        sql(capture.get(), "DELETE FROM owner_nodes");
        rejects("live missing scratch tree cannot omit owner funds", [&] { (void)node.balance(recipient); });
        rejects("detected scratch damage invalidates all node operations", [&] { (void)node.chain(); }, "reopen");
    }
    auto reopened = open_disk(path, mode);
    require(reopened.balance(recipient) == 50 * COIN, "reopen independently restores complete owner funds");
    reopened.verify();
}

void policy_failure(const std::filesystem::path& path, const Forks& fixture, const Hash& recipient,
                    ChainstateMode mode) {
    seed(path, fixture);
    Chain chain(params);
    BlockLog legacy(path, chain.tip(), params.network);
    Chainstate storage(path, params);
    storage.load(chain, legacy, mode, {}, true);
    Amount balance = 0;
    const auto read = [&] {
        balance = 0;
        storage.for_owner_coins(chain, recipient, [&](const auto&, const Coin& coin) { balance += coin.output.amount; });
    };
    read();
    require(balance == 50 * COIN, "initial owner balance");
    rejects("ordinary policy callback failure keeps published owner state", [&] {
        storage.accept_block(chain, fixture.a2, now, [](const ChainUpdate&) { throw Error("policy callback failure"); });
    }, "policy callback");
    read();
    require(chain.tip() == id(fixture.funding) && balance == 50 * COIN &&
            storage.accept_block(chain, fixture.a2, now).tip_changed,
            "ordinary policy failure permits query and immediate retry without reopen");
}
void preflight_retry(const std::filesystem::path& path, const Forks& fixture, const Hash& recipient,
                     ChainstateMode mode) {
    seed(path, fixture);
    ConnectionCapture primary_capture;
    Capture owner_capture;
    Chain chain(params);
    BlockLog legacy(path, chain.tip(), params.network);
    Chainstate storage(path, params);
    storage.load(chain, legacy, mode, {}, true);
    auto* primary_db = primary_capture.get();
    CommitHook owner_commit(owner_capture.get(), false);
    bool denied = false;
    const auto deny_root = +[](void* context, int action, const char* table,
                               const char*, const char*, const char*) {
        if (action == SQLITE_READ && table && std::string_view(table) == "branch_roots") {
            *static_cast<bool*>(context) = true;
            return SQLITE_DENY;
        }
        return SQLITE_OK;
    };
    rejects("a preflight root read can fail after policy preparation", [&] {
        storage.accept_block(chain, fixture.a2, now, [&](const ChainUpdate&) {
            require(sqlite3_set_authorizer(primary_db, deny_root, &denied) == SQLITE_OK,
                    "inject the preflight primary read failure");
        });
    });
    require(sqlite3_set_authorizer(primary_db, nullptr, nullptr) == SQLITE_OK,
            "remove the preflight read failure");
    require(denied && owner_commit.calls == 0 && chain.tip() == id(fixture.funding),
            "preflight failure leaves no committed owner preparation");
    Amount balance = 0;
    storage.for_owner_coins(chain, recipient,
        [&](const auto&, const Coin& coin) { balance += coin.output.amount; });
    require(balance == 50 * COIN && storage.accept_block(chain, fixture.a2, now).tip_changed &&
            owner_commit.calls == 1, "a fully rolled-back preflight failure permits immediate query and retry");
}
void prepared_boundary(const std::filesystem::path& path, const Forks& fixture, ChainstateMode mode) {
    seed(path, fixture);
    ConnectionCapture primary_capture;
    Capture owner_capture;
    auto node = open_disk(path, mode);
    struct Guard {
        sqlite3* primary;
        sqlite3* owner;
        unsigned owner_commits = 0;
        unsigned late_reads = 0;
        Guard(sqlite3* primary_db, sqlite3* owner_db) : primary(primary_db), owner(owner_db) {
            const auto deny_late_read = +[](void* context, int action, const char* table,
                                            const char*, const char*, const char*) {
                auto& guard = *static_cast<Guard*>(context);
                if (guard.owner_commits != 0 && action == SQLITE_READ && table &&
                    std::string_view(table) == "branch_roots") {
                    ++guard.late_reads;
                    return SQLITE_DENY;
                }
                return SQLITE_OK;
            };
            require(sqlite3_set_authorizer(primary, deny_late_read, this) == SQLITE_OK,
                    "guard primary root reads after owner preparation");
            sqlite3_commit_hook(owner, +[](void* context) {
                ++static_cast<Guard*>(context)->owner_commits;
                return 0;
            }, this);
        }
        ~Guard() {
            sqlite3_commit_hook(owner, nullptr, nullptr);
            sqlite3_set_authorizer(primary, nullptr, nullptr);
        }
    } guard(primary_capture.get(), owner_capture.get());
    const auto change = node.accept_block(fixture.a2, now);
    require(guard.owner_commits == 1 && guard.late_reads == 0 && change.tip_changed,
            "owner preparation is followed only by guarded publication and primary commit");
}
void allocation_after_ack(const std::filesystem::path& path, const Forks& fixture, const Hash& recipient,
                          ChainstateMode mode) {
    seed(path, fixture);
    ConnectionCapture capture;
    Chain chain(params);
    BlockLog legacy(path, chain.tip(), params.network);
    Chainstate storage(path, params);
    storage.load(chain, legacy, mode, {}, true);
    ChainChange change;
    {
        WalHook hook(capture.get(), WalAction::deny_allocation);
        {
            allocation_fault::Scope scope;
            change = storage.accept_block(chain, fixture.a2, now);
        }
        require(hook.calls == 1 && change.tip_changed,
                "selected owner and chain publication allocate nothing after WAL acknowledgement");
    }
    require_closed(capture.get());
    Utxos observed, expected;
    for (const auto& [point, coin] : fixture.states.at(id(fixture.a2)).coins)
        if (coin.output.owner == recipient) expected.emplace(point, coin);
    storage.for_owner_coins(chain, recipient, [&](const auto& point, const auto& coin) { observed.emplace(point, coin); });
    require(observed == expected, "acknowledged owner publication exposes the exact new funds");
}
} // namespace

int main() {
    try {
        require_crypto();
        bounded_owner_work();
        delta_publication();
        delta_preconditions();
        scratch_corruption();
        TemporaryDirectory temp;
        const auto alice = KeyPair::generate(), bob = KeyPair::generate();
        const Forks fixture(alice, bob);
        for (const auto mode : {ChainstateMode::normal, ChainstateMode::indexed_metadata}) {
            const auto base = temp.path / (mode == ChainstateMode::normal ? "resident-metadata" : "indexed-metadata");
            std::filesystem::create_directory(base);
            live_scratch_failure(base / "prepare", fixture, alice.owner(), false, mode);
            live_scratch_failure(base / "commit", fixture, alice.owner(), true, mode);
            live_damage(base / "damage", fixture, alice.owner(), mode);
            policy_failure(base / "policy", fixture, alice.owner(), mode);
            preflight_retry(base / "preflight-retry", fixture, alice.owner(), mode);
            prepared_boundary(base / "prepared-boundary", fixture, mode);
            allocation_after_ack(base / "ack", fixture, alice.owner(), mode);
        }
        std::cout << "owner index: " << checks << " checks passed\n";
        return 0;
    } catch (const std::exception& error) {
        std::cerr << error.what() << '\n';
        return 1;
    }
}
