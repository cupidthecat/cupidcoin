// Copyright (c) 2026 The CupidCoin developers. Distributed under the MIT license.
#include "branch_support.hpp"
#include "cupid/hd_wallet.hpp"
#include "cupid/wallet_history_index.hpp"
#include <exception>
#include <iostream>
#include <sys/wait.h>

namespace {
using namespace branch_test;

class HistoryDatabase {
public:
    explicit HistoryDatabase(const std::filesystem::path& directory) {
        if (sqlite3_open_v2((directory / "wallet-history.sqlite").c_str(), &db,
                            SQLITE_OPEN_READWRITE, nullptr) != SQLITE_OK) {
            sqlite3_close(db);
            throw Error("cannot open history test database");
        }
    }
    ~HistoryDatabase() { sqlite3_close(db); }
    HistoryDatabase(const HistoryDatabase&) = delete;
    HistoryDatabase& operator=(const HistoryDatabase&) = delete;
    void execute(const std::string& sql) { Database(db).execute(sql); }
    std::uint64_t height() const {
        return static_cast<std::uint64_t>(Database(db).scalar("SELECT height FROM history_meta"));
    }
    Bytes tip() const { return Database(db).bytes("SELECT tip FROM history_meta"); }
    sqlite3* db = nullptr;
};

void same_history(const HistoryPage& actual, const HistoryPage& expected) {
    require(actual.tip == expected.tip && actual.tip_height == expected.tip_height &&
            actual.first_height == expected.first_height && actual.next_height == expected.next_height &&
            actual.entries.size() == expected.entries.size(), "indexed history page identity matches source");
    for (std::size_t i = 0; i < actual.entries.size(); ++i) {
        const auto& a = actual.entries[i];
        const auto& b = expected.entries[i];
        require(a.txid == b.txid && a.block == b.block && a.height == b.height &&
                a.confirmations == b.confirmations && a.coinbase == b.coinbase &&
                a.received == b.received && a.spent == b.spent,
                "indexed transaction and gross amounts match direct source history");
    }
}

void check_queries(const WalletHistoryIndex& index, const Node& node, const WatchOwners& owners) {
    auto indexed = index.history(owners, 1, 1);
    auto direct = watch_history(node, owners, 1, 1);
    for (;;) {
        same_history(indexed.history, direct.history);
        require(indexed.owners == owners && indexed.continuation().has_value() == direct.continuation().has_value(),
                "index preserves canonical owner set and continuation");
        if (!indexed.continuation()) break;
        indexed = index.history(*indexed.continuation(), 2);
        direct = watch_history(node, *direct.continuation(), 2);
    }
    const auto tip_height = node.chain().tip_header().height;
    require(index.history(owners, tip_height + 1, 1).history.entries.empty(),
            "one past tip is a final empty history page");
    rejects("history starts beyond tip", [&] { index.history(owners, tip_height + 2, 1); });
    rejects("history exceeds page bound", [&] { index.history(owners, 1, MAX_HISTORY_BLOCKS + 1); });
    rejects("history starts at genesis", [&] { index.history(owners, 0, 1); });
    const auto first = index.first_receipts(owners);
    require(first.tip == node.chain().tip() && first.tip_height == tip_height &&
            first.entries.size() == owners.values().size(), "first-receipt snapshot identifies every owner");
    for (std::size_t i = 0; i < first.entries.size(); ++i) {
        const auto& receipt = first.entries[i];
        require(receipt.owner == owners.values()[i], "first receipts are in canonical owner order");
        std::optional<std::uint64_t> expected;
        for (std::uint64_t height = 1; height <= tip_height && !expected; ++height) {
            const auto page = confirmed_history(node, receipt.owner, height, 1);
            for (const auto& entry : page.entries)
                if (entry.received != 0) { expected = height; break; }
        }
        require(receipt.height == expected, "first receipt matches direct selected history");
    }
}

void check_forks(const std::filesystem::path& directory, const KeyPair& alice, const KeyPair& bob) {
    const Forks fixture(alice, bob);
    const auto outsider = KeyPair::generate().owner();
    const WatchOwners owners(std::array{alice.owner(), bob.owner(), outsider});
    Hash final_tip{};
    {
        Node node(directory, params);
        WalletHistoryIndex index(node);
        require(index.last_refresh().source_blocks_read == 0, "genesis needs no source blocks");
        check_queries(index, node, owners);
        fixture.before_win(node);
        rejects("stale history at new tip", [&] { index.history(owners, 1, 1); }, "tip changed");
        rejects("stale first-receipt query", [&] { index.first_receipts(owners); }, "tip changed");
        std::uint64_t progress = 0;
        const auto built = index.refresh([&](const HistoryIndexProgress& page) {
            require(page.tip == id(fixture.a4) && page.tip_height == 4 &&
                    page.checked_height == ++progress, "refresh progress covers every height in order");
        });
        require(built.source_blocks_read == 4 && built.retained_blocks == 0 && progress == 4,
                "genesis extension scans only new source blocks");
        check_queries(index, node, owners);
        const auto same_block = index.history(WatchOwners(std::array<Hash, 1>{bob.owner()}), 2, 1).history;
        require(same_block.entries.size() == 2 &&
                same_block.entries[0].received == 7 * COIN &&
                same_block.entries[1].spent == 7 * COIN,
                "same-block receipt and spend survive indexing");
        const auto cursor = *index.history(owners, 1, 1).continuation();
        const auto unchanged = index.refresh();
        require(unchanged.source_blocks_read == 0 && unchanged.retained_blocks == 4 &&
                unchanged.removed_blocks == 0, "unchanged refresh uses the verified history commitment");

        // The verified rollback-journal snapshot must prevent another
        // connection from committing a mutation until the snapshot is released.
        {
            HistoryDatabase writer(directory);
            const auto result = sqlite3_exec(writer.db, "UPDATE events SET received=received+1 WHERE height=1",
                                             nullptr, nullptr, nullptr);
            require(result == SQLITE_BUSY, "verified history read transaction pins the data");
            if (sqlite3_get_autocommit(writer.db) == 0) writer.execute("ROLLBACK");
        }
        check_queries(index, node, owners);

        node.accept_block(fixture.b5, now);
        rejects("old view after winning fork", [&] { index.history(cursor, 1); }, "tip changed");
        const auto switched = index.refresh();
        require(switched.tip == id(fixture.b5) && switched.retained_blocks == 1 &&
                switched.removed_blocks == 3 && switched.source_blocks_read == 4,
                "winning fork retains common prefix and replaces disconnected suffix");
        rejects("old cursor on refreshed index", [&] { index.history(cursor, 1); }, "tip changed");
        check_queries(index, node, owners);
        node.accept_block(fixture.a5, now);
        require(index.last_refresh().tip == id(fixture.b5), "losing fork does not stale selected history");
        node.accept_block(fixture.a6, now);
        const auto reversed = index.refresh();
        require(reversed.tip == id(fixture.a6) && reversed.retained_blocks == 1 &&
                reversed.removed_blocks == 4 && reversed.source_blocks_read == 5,
                "reverse reorganization replaces history again");
        check_queries(index, node, owners);
        final_tip = reversed.tip;
    }
    {
        Node node(directory, params);
        WalletHistoryIndex index(node);
        const auto report = index.last_refresh();
        require(report.tip == final_tip && report.retained_blocks == 6 &&
                report.source_blocks_read == 6 && report.removed_blocks == 0,
                "reopen verifies every cached source block instead of trusting stored digests");
        check_queries(index, node, owners);
    }
}

/** Recompute the documented digest from changed database rows. It is not an
 * authority: the expected digest comes from the independently loaded source. */
Hash forged_digest(HistoryDatabase& cache, std::uint64_t height) {
    const auto height_text = std::to_string(height);
    Bytes transcript;
    append_integer(transcript, height, 8);
    const auto id_bytes = Database(cache.db).bytes("SELECT id FROM history_blocks WHERE height=" + height_text);
    transcript.insert(transcript.end(), id_bytes.begin(), id_bytes.end());
    Query query(cache.db, "SELECT position,owner,txid,coinbase,received,spent FROM events WHERE height=" +
                          height_text + " ORDER BY position,owner");
    while (query.row()) {
        append_integer(transcript, static_cast<std::uint64_t>(query.integer(0)), 4);
        for (int column : {1, 2}) {
            const auto bytes = query.bytes(column);
            transcript.insert(transcript.end(), bytes.begin(), bytes.end());
        }
        append_integer(transcript, static_cast<std::uint64_t>(query.integer(3)), 1);
        append_integer(transcript, static_cast<std::uint64_t>(query.integer(4)), 8);
        append_integer(transcript, static_cast<std::uint64_t>(query.integer(5)), 8);
    }
    return tagged_hash("CupidCoin/wallet-history-block/v1", transcript);
}

void check_refresh_transaction_gaps(const std::filesystem::path& directory,
                                    const KeyPair& alice, const KeyPair& bob) {
    const Forks fixture(alice, bob);
    const WatchOwners owners(std::array{alice.owner(), bob.owner()});
    for (const std::string_view begin : {"BEGIN IMMEDIATE", "BEGIN"}) {
        const auto path = directory / (begin == "BEGIN" ? "before-pin" : "before-refresh");
        Node node(path, params);
        fixture.before_win(node);
        {
            ConnectionCapture capture;
            WalletHistoryIndex index(node);
            HistoryDatabase writer(path);
            struct Mutation {
                HistoryDatabase& writer;
                std::string_view begin;
                bool committed = false;
                std::exception_ptr failure{};
            } mutation{writer, begin};
            const auto write_between_transactions = [](unsigned, void* cookie, void* statement, void*) noexcept {
                auto& state = *static_cast<Mutation*>(cookie);
                const auto* sql = sqlite3_sql(static_cast<sqlite3_stmt*>(statement));
                if (!sql || sql != state.begin || state.committed || state.failure) return 0;
                try {
                    state.writer.execute("BEGIN IMMEDIATE");
                    state.writer.execute("UPDATE events SET received=received+1 WHERE height=1");
                    state.writer.execute("UPDATE history_blocks SET digest=" +
                                         blob(forged_digest(state.writer, 1)) + " WHERE height=1");
                    state.writer.execute("COMMIT");
                    state.committed = true;
                } catch (...) {
                    state.failure = std::current_exception();
                }
                return 0;
            };
            auto* db = capture.get();
            require(sqlite3_trace_v2(db, SQLITE_TRACE_STMT, write_between_transactions, &mutation) == SQLITE_OK,
                    "install wallet history transaction-gap test");
            rejects("forgery between wallet history transactions", [&] { index.refresh(); },
                    "rows disagree with verified source");
            sqlite3_trace_v2(db, 0, nullptr, nullptr);
            if (mutation.failure) std::rethrow_exception(mutation.failure);
            require(mutation.committed, "another connection committed matching false events and digest");
            rejects("failed refresh cannot serve indexed history", [&] { index.history(owners, 1, 1); },
                    "snapshot is unavailable");
        }
        WalletHistoryIndex rebuilt(node, HistoryIndexMode::rebuild);
        check_queries(rebuilt, node, owners);
    }
}

void check_corruption(const std::filesystem::path& directory, const KeyPair& alice, const KeyPair& bob) {
    const Forks fixture(alice, bob);
    const WatchOwners owners(std::array{alice.owner(), bob.owner()});
    Node node(directory, params);
    fixture.before_win(node);
    {
        WalletHistoryIndex index(node);
        check_queries(index, node, owners);
    }
    const auto repair = [&](std::uint64_t old_blocks) {
        WalletHistoryIndex index(node, HistoryIndexMode::rebuild);
        require(index.last_refresh().source_blocks_read == 4 && index.last_refresh().retained_blocks == 0 &&
                index.last_refresh().removed_blocks == old_blocks,
                "explicit rebuild verifies complete selected source");
        check_queries(index, node, owners);
    };
    const auto reject_cache = [&](const char* label) {
        rejects(label, [&] { WalletHistoryIndex invalid(node); });
        std::uint64_t old_blocks = 0;
        {
            HistoryDatabase cache(directory);
            old_blocks = static_cast<std::uint64_t>(Database(cache.db).scalar("SELECT count(*) FROM history_blocks"));
        }
        repair(old_blocks);
    };
    {
        HistoryDatabase cache(directory);
        const auto digest = forged_digest(cache, 1);
        require(Database(cache.db).bytes("SELECT digest FROM history_blocks WHERE height=1") ==
                Bytes(digest.begin(), digest.end()),
                "test transcript matches the authentic original digest");
    }
    {
        HistoryDatabase cache(directory);
        cache.execute("UPDATE events SET received=received+1 WHERE height=1");
        cache.execute("UPDATE history_blocks SET digest=" + blob(forged_digest(cache, 1)) + " WHERE height=1");
    }
    reject_cache("self-consistent forged amount and digest");
    {
        HistoryDatabase cache(directory);
        cache.execute("DELETE FROM events WHERE height=1");
        cache.execute("UPDATE history_blocks SET digest=" + blob(forged_digest(cache, 1)) + " WHERE height=1");
    }
    reject_cache("self-consistent missing receipt rows");
    {
        HistoryDatabase cache(directory);
        cache.execute("INSERT INTO events SELECT height,position+100,owner,txid,coinbase,received,spent "
                      "FROM events WHERE height=1");
        cache.execute("UPDATE history_blocks SET digest=" + blob(forged_digest(cache, 1)) + " WHERE height=1");
    }
    reject_cache("self-consistent extra rows");
    {
        HistoryDatabase cache(directory);
        cache.execute("DELETE FROM events WHERE height=2; DELETE FROM history_blocks WHERE height=2");
    }
    reject_cache("missing selected block marker");
    {
        HistoryDatabase cache(directory);
        cache.execute("UPDATE history_meta SET height=1,tip=(SELECT id FROM history_blocks WHERE height=1)");
    }
    reject_cache("metadata falsely truncates coverage");
    {
        HistoryDatabase cache(directory);
        cache.execute("INSERT INTO events SELECT 999,position,owner,txid,coinbase,received,spent "
                      "FROM events WHERE height=1");
    }
    reject_cache("orphan history events");

    // The cache does not become an alternative authority when a source body
    // cannot be verified against the already loaded Node index.
    {
        Database source(directory);
        const auto where = " WHERE id=" + blob(id(fixture.a2));
        const auto original = source.bytes("SELECT body_hash FROM blocks" + where);
        source.execute("UPDATE blocks SET body_hash=zeroblob(48)" + where);
        rejects("cache cannot hide corrupted source at open", [&] { WalletHistoryIndex invalid(node); });
        source.execute("UPDATE blocks SET body_hash=" + blob(original) + where);
        WalletHistoryIndex index(node);
        check_queries(index, node, owners);
    }
    {
        const auto file = directory / "wallet-history.sqlite";
        const auto displaced = directory / "displaced-history.sqlite";
        {
            WalletHistoryIndex index(node);
            std::filesystem::rename(file, displaced);
            std::filesystem::copy_file(displaced, file);
            rejects("verified database name was replaced", [&] { index.first_receipts(owners); }, "identity");
            rejects("cannot refresh displaced database handle", [&] { index.refresh(); }, "identity");
        }
        std::filesystem::remove(displaced);
        WalletHistoryIndex index(node);
        check_queries(index, node, owners);
    }
    {
        HistoryDatabase cache(directory);
        cache.execute("DROP INDEX events_by_owner");
    }
    rejects("missing index schema", [&] { WalletHistoryIndex invalid(node); }, "schema");
    rejects("rebuild cannot modify unrecognized schema", [&] {
        WalletHistoryIndex invalid(node, HistoryIndexMode::rebuild);
    }, "schema");
    node.verify();
}

void check_interruption(const std::filesystem::path& directory, const KeyPair& alice, const KeyPair& bob) {
    const Forks fixture(alice, bob);
    const WatchOwners owners(std::array{alice.owner(), bob.owner()});
    const auto saved = directory / "old-history.sqlite";
    {
        Node node(directory, params);
        node.accept_block(fixture.funding, now);
        {
            WalletHistoryIndex index(node);
            require(index.last_refresh().tip == id(fixture.funding), "initial history generation committed");
        }
        std::filesystem::copy_file(directory / "wallet-history.sqlite", saved);
        node.accept_block(fixture.a2, now);
        node.accept_block(fixture.a3, now);
    }
    const auto child = ::fork();
    require(child >= 0, "fork history crash test");
    if (child == 0) {
        try {
            Node node(directory, params);
            WalletHistoryIndex index(node, HistoryIndexMode::normal, [](const HistoryIndexProgress& progress) {
                if (progress.checked_height == 2) ::_exit(77);
            });
        } catch (...) { ::_exit(78); }
        ::_exit(79);
    }
    int status = 0;
    require(::waitpid(child, &status, 0) == child && WIFEXITED(status) && WEXITSTATUS(status) == 77,
            "child stopped after staging new history rows before commit");
    {
        HistoryDatabase cache(directory);
        const auto tip = id(fixture.funding);
        require(cache.height() == 1 && cache.tip() == Bytes(tip.begin(), tip.end()),
                "interrupted transaction preserves previously committed metadata");
        require(Database(cache.db).scalar("SELECT count(*) FROM history_blocks") == 1,
                "interrupted transaction publishes no partial block coverage");
    }
    {
        Node node(directory, params);
        WalletHistoryIndex index(node);
        require(index.last_refresh().retained_blocks == 1 && index.last_refresh().source_blocks_read == 3,
                "reopen verifies old prefix and rebuilds interrupted suffix");
        check_queries(index, node, owners);
        node.accept_block(fixture.a4, now);
        rejects("refresh interruption by caller", [&] {
            index.refresh([](const HistoryIndexProgress& progress) {
                if (progress.checked_height == 4) throw Error("cancelled");
            });
        }, "cancelled");
        rejects("failed refresh cannot expose stale results", [&] { index.first_receipts(owners); });
        HistoryDatabase cache(directory);
        require(cache.height() == 3 && Database(cache.db).scalar("SELECT count(*) FROM history_blocks") == 3,
                "cancelled refresh rolled back all staged rows");
    }
    // Restore an older, internally consistent cache file. It must be verified
    // against current source and extended, never treated as complete at height 1.
    std::filesystem::copy_file(saved, directory / "wallet-history.sqlite",
                               std::filesystem::copy_options::overwrite_existing);
    const auto committed_child = ::fork();
    require(committed_child >= 0, "fork committed history crash test");
    if (committed_child == 0) {
        try {
            Node node(directory, params);
            WalletHistoryIndex index(node);
            const auto report = index.last_refresh();
            if (report.retained_blocks != 1 || report.source_blocks_read != 4 ||
                report.tip != id(fixture.a4)) ::_exit(81);
            ::_exit(80);
        } catch (...) { ::_exit(82); }
    }
    require(::waitpid(committed_child, &status, 0) == committed_child && WIFEXITED(status) &&
            WEXITSTATUS(status) == 80, "rolled-back cache refreshed and process stopped after successful commit");
    {
        HistoryDatabase cache(directory);
        const auto tip = id(fixture.a4);
        require(cache.height() == 4 && cache.tip() == Bytes(tip.begin(), tip.end()) &&
                Database(cache.db).scalar("SELECT count(*) FROM history_blocks") == 4,
                "abrupt exit after commit preserves complete published generation");
    }
    {
        Node node(directory, params);
        WalletHistoryIndex index(node);
        require(index.last_refresh().retained_blocks == 4 && index.last_refresh().source_blocks_read == 4 &&
                index.last_refresh().tip == id(fixture.a4), "reopen verifies committed generation against current chain");
        check_queries(index, node, owners);
    }
}

void check_large_recovery(const std::filesystem::path& directory, const KeyPair& miner) {
    const auto pass_text = std::string_view("disposable indexed recovery passphrase");
    const std::span<const Byte> pass(reinterpret_cast<const Byte*>(pass_text.data()), pass_text.size());
    const auto wallet = directory / "wallet.chd";
    const auto stale = directory / "stale.chd";
    create_directories_durable(directory);
    std::array<Byte, REGTEST_WALLET_ROOT_BYTES> root{};
    root.front() = 42;
    using Wallet = RegtestHdWallet;
    Wallet::recover(wallet, pass, root, {1, 0});
    Wallet::backup(wallet, pass, stale, pass);
    Wallet::advance_recovery(wallet, pass, {300, 2});
    const auto early = Wallet::export_owners(wallet, pass, WalletPurpose::receive, 0, 1).front();
    const auto late = Wallet::export_owners(wallet, pass, WalletPurpose::receive, 260, 1).front();
    const auto unused = Wallet::export_owners(wallet, pass, WalletPurpose::receive, 299, 1).front();
    const auto changed = Wallet::export_owners(wallet, pass, WalletPurpose::change, 1, 1).front();
    Node node(directory / "chain", params);
    const auto a1 = candidate(node.chain().tip_header(), early.owner, 1);
    const auto a2 = candidate(a1.header, late.owner, 2);
    node.accept_block(a1, now);
    node.accept_block(a2, now);
    const auto key = Wallet::key(wallet, pass, WalletPurpose::receive, 260);
    const auto tx = spend(point(a2.transactions.front()), coin(a2.transactions.front(), 2),
                          key, miner.owner(), 1000);
    const auto a3 = candidate(a2.header, changed.owner, 3, {tx}, 1000);
    node.accept_block(a3, now);
    WalletHistoryIndex index(node);
    std::map<Hash, HdRecoveryAddress> indexed, direct;
    const auto collect = [](auto& entries, const HdRecoveryPage& page) {
        require(page.addresses.size() <= MAX_HD_EXPORT_PAGE, "recovery retains bounded owner pages");
        for (const auto& entry : page.addresses)
            require(entries.emplace(entry.address.owner, entry).second, "one recovery entry per derived owner");
    };
    const auto from_index = Wallet::scan_recovery_indexed(stale, pass, index, {300, 2},
        [&](const HdRecoveryPage& page) { collect(indexed, page); });
    const auto from_source = Wallet::scan_recovery(stale, pass, node, {300, 2},
        [&](const HdRecoveryPage& page) { collect(direct, page); });
    require(from_index.tip == from_source.tip && from_index.scanned == HdWalletState{300, 2} &&
            from_index.issued_at_start == HdWalletState{1, 0} &&
            from_index.observed == HdWalletState{261, 2} && from_index.observed == from_source.observed &&
            indexed.size() == 302 && indexed.size() == direct.size(), "indexed recovery covers 302 owners");
    for (const auto& [owner, a] : indexed) {
        const auto& b = direct.at(owner);
        require(a.address == b.address && a.first_received_height == b.first_received_height &&
                a.confirmed == b.confirmed && a.mature_next_block == b.mature_next_block,
                "indexed recovery agrees with direct block scan for each owner");
    }
    require(indexed.at(late.owner).first_received_height == 2 && indexed.at(late.owner).confirmed == 0 &&
            !indexed.at(unused.owner).first_received_height && indexed.at(changed.owner).confirmed == 50 * COIN + 1000 &&
            Wallet::load(stale, pass) == HdWalletState{1, 0},
            "spent-only owner recovered without inventing never-funded issuance");
    auto branch = a1;
    for (unsigned i = 0; i < 3; ++i) {
        branch = candidate(branch.header, miner.owner(), 20 + i);
        node.accept_block(branch, now);
    }
    rejects("even empty indexed recovery rejects stale tip", [&] {
        Wallet::scan_recovery_indexed(stale, pass, index, {});
    }, "tip changed");
    index.refresh();
    const auto after = Wallet::scan_recovery_indexed(stale, pass, index, {300, 2});
    require(after.tip == id(branch) && after.observed == HdWalletState{1, 0} &&
            Wallet::load(stale, pass) == HdWalletState{1, 0},
            "winning fork removes disconnected receipt history without mutating backup counters");
}

void check_network_binding(const std::filesystem::path& directory, const KeyPair& miner) {
    const auto regtest = directory / "regtest";
    const auto private_test = directory / "private-test";
    const auto changed_params = directory / "changed-params";
    constexpr auto private_profile = private_test_params();
    const WatchOwners owners(std::array<Hash, 1>{miner.owner()});
    const auto cache_name = "wallet-history.sqlite";
    {
        Node node(regtest);
        node.mine(miner.owner(), now);
        WalletHistoryIndex history(node);
        require(history.first_receipts(owners).entries.front().height == 1,
                "regtest history contains funded owner");
    }
    {
        Node node(private_test, private_profile);
        std::filesystem::copy_file(regtest / cache_name, private_test / cache_name);
        const auto original = read_file(private_test / cache_name, 1024 * 1024);
        rejects("regtest cache rejected by private-test", [&] {
            WalletHistoryIndex history(node);
        }, "another chain or parameter set");
        rejects("explicit rebuild cannot repurpose a regtest cache", [&] {
            WalletHistoryIndex history(node, HistoryIndexMode::rebuild);
        }, "another chain or parameter set");
        require(read_file(private_test / cache_name, 1024 * 1024) == original,
                "foreign cache not overwritten");
        std::filesystem::remove(private_test / cache_name);
        node.mine(miner.owner(), now);
        WalletHistoryIndex history(node);
        check_queries(history, node, owners);
        require(history.first_receipts(owners).entries.front().height == 1,
                "private-test history contains funded owner");
    }
    {
        Node node(regtest);
        std::filesystem::copy_file(private_test / cache_name, regtest / cache_name,
                                   std::filesystem::copy_options::overwrite_existing);
        rejects("private-test cache rejected by regtest", [&] {
            WalletHistoryIndex history(node);
        }, "another chain or parameter set");
    }
    {
        auto other = private_profile;
        ++other.coinbase_maturity;
        Node node(changed_params, other);
        require(node.chain().genesis_id() == block_id(genesis_block(private_profile).header),
                "parameter binding test shares genesis");
        std::filesystem::copy_file(private_test / cache_name, changed_params / cache_name);
        rejects("same genesis with different consensus parameters", [&] {
            WalletHistoryIndex history(node);
        }, "another chain or parameter set");
    }
}
} // namespace

int main() {
    try {
        TemporaryDirectory temporary;
        const auto alice = KeyPair::generate();
        const auto bob = KeyPair::generate();
        check_forks(temporary.path / "forks", alice, bob);
        check_corruption(temporary.path / "corruption", alice, bob);
        check_refresh_transaction_gaps(temporary.path / "transaction-gaps", alice, bob);
        check_interruption(temporary.path / "interruption", alice, bob);
        check_large_recovery(temporary.path / "large", bob);
        check_network_binding(temporary.path / "profiles", bob);
        std::cout << checks << " persistent history checks passed\n";
        return 0;
    } catch (const std::exception& error) {
        std::cerr << error.what() << '\n';
        return 1;
    }
}
