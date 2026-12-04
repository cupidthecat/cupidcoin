// Copyright (c) 2026 The CupidCoin developers. Distributed under the MIT license.
#include "../src/root_authority.hpp"
#include "branch_support.hpp"
#include <chrono>
#include <iostream>

namespace {
using namespace branch_test;
using detail::RootAuthority;
sqlite3* workspace = nullptr;
int capture_workspace(sqlite3* db, char**, const sqlite3_api_routines*) {
    const auto* path = sqlite3_db_filename(db, "main");
    if ((!path || !*path) && !workspace) workspace = db;
    return SQLITE_OK;
}
class Capture {
public:
    Capture() {
        require(!workspace && sqlite3_auto_extension(reinterpret_cast<void (*)()>(capture_workspace)) == SQLITE_OK,
                "capture temporary authority connection");
    }
    ~Capture() {
        sqlite3_cancel_auto_extension(reinterpret_cast<void (*)()>(capture_workspace));
        workspace = nullptr;
    }
    sqlite3* get() const {
        require(workspace != nullptr, "temporary authority connection exists");
        return workspace;
    }
};
void sql(sqlite3* db, const std::string& command) {
    require(sqlite3_exec(db, command.c_str(), nullptr, nullptr, nullptr) == SQLITE_OK, "fixture SQL mutation");
}
Hash value(std::uint64_t index, Byte domain) {
    std::array<Byte, 9> bytes{};
    bytes.front() = domain;
    for (std::size_t i = 0; i < 8; ++i) bytes[i + 1] = static_cast<Byte>(index >> (8 * i));
    return tagged_hash("CupidCoin/root-authority-test/v1", bytes);
}
void corruption() {
    const auto id = value(1, 0), root = value(1, 1), other = value(2, 0);
    {
        Capture capture;
        RootAuthority authority;
        authority.begin();
        authority.insert(id, root);
        authority.insert(other, root);
        authority.commit();
        sql(capture.get(), "UPDATE verified SET tag=(SELECT tag FROM verified WHERE id=" + blob(other) +
                           ") WHERE id=" + blob(id));
        rejects("tag from another block cannot authenticate the same root", [&] { (void)authority.require(id); });
        rejects("corrupt authority remains unavailable", [&] { (void)authority.require(other); });
    }
    {
        Capture capture;
        RootAuthority authority;
        authority.begin();
        authority.insert(id, root);
        authority.commit();
        sql(capture.get(), "UPDATE verified SET root=" + blob(value(3, 1)));
        rejects("modified root does not authenticate", [&] { (void)authority.require(id); });
    }
    {
        RootAuthority authority;
        authority.begin();
        authority.insert(id, root);
        rejects("duplicate insertion is not a replacement", [&] { authority.insert(id, root); });
        rejects("failed writer cannot commit", [&] { authority.commit(); });
    }
    {
        RootAuthority authority;
        rejects("unknown root is never accepted as empty", [&] { (void)authority.require(id); });
    }
}
void long_history() {
    constexpr std::uint64_t count = 100'000;
    RootAuthority authority;
    const auto start = std::chrono::steady_clock::now();
    authority.begin();
    for (std::uint64_t i = 0; i < count; ++i) {
        // Deterministic but dispersed IDs exercise page splits and eviction.
        authority.insert(value(i, 0), value(i, 1));
        if (i != 0 && i % 997 == 0)
            require(authority.require(value(i / 2, 0)) == value(i / 2, 1),
                    "cold historical parent remains independently authenticated");
    }
    authority.commit();
    const auto committed = std::chrono::steady_clock::now();
    const auto before = authority.stats();
    for (std::uint64_t i = 0; i < count; i += 17)
        require(authority.require(value((i * 104729) % count, 0)) == value((i * 104729) % count, 1),
                "dispersed reads authenticate exact root after cache eviction");
    const auto after = authority.stats();
    const auto end = std::chrono::steady_clock::now();
    require(before.records == count && after.records == count, "authority retains all admitted records");
    require(before.file_bytes > 10 * 1024 * 1024 && before.cache_writes > 0,
            "large authority spills to file-backed storage");
    require(before.cache_bytes <= 2 * 1024 * 1024 && after.cache_bytes <= 2 * 1024 * 1024,
            "page cache remains within the measured 2 MiB allowance");
    std::cout << "root authority records=" << count << " logical_file_bytes=" << before.file_bytes
              << " cache_bytes=" << after.cache_bytes << " cache_writes=" << before.cache_writes
              << " build_ms=" << std::chrono::duration_cast<std::chrono::milliseconds>(committed - start).count()
              << " read_ms=" << std::chrono::duration_cast<std::chrono::milliseconds>(end - committed).count() << '\n';
}
void publication_failure(const std::filesystem::path& path, const Forks& fixture) {
    RestartAnchor before;
    {
        Capture capture;
        Node node(path, params, ChainstateMode::persistent_branches);
        node.accept_block(fixture.funding, now);
        before = node.restart_anchor();
        bool reached = false;
        const auto deny = +[](void* context, int operation, const char* table, const char*, const char*, const char*) {
            if (operation == SQLITE_INSERT && table && std::string_view(table) == "verified") {
                *static_cast<bool*>(context) = true;
                return SQLITE_DENY;
            }
            return SQLITE_OK;
        };
        require(sqlite3_set_authorizer(capture.get(), deny, &reached) == SQLITE_OK,
                "inject authority insertion failure");
        rejects("authority failure aborts main publication", [&] { node.accept_block(fixture.a2, now); });
        require(reached, "actual authority insertion was denied");
        require(sqlite3_set_authorizer(capture.get(), nullptr, nullptr) == SQLITE_OK, "remove authority fault");
        rejects("uncertain authority must reopen", [&] { (void)node.chain(); });
        Database db(path);
        require(db.scalar("SELECT count(*) FROM blocks") == 1 &&
                db.scalar("SELECT count(*) FROM branch_roots") == 1,
                "main transaction leaves no speculative block or root");
    }
    {
        Node node(path, params, ChainstateMode::normal, {}, unix_time, before);
        require(node.restart_anchor() == before && !node.chain().contains(id(fixture.a2)),
                "fresh authority derives only committed history");
        require(node.accept_block(fixture.a2, now).added, "reopen permits exact retry");
        node.verify();
    }
}
void live_corruption(const std::filesystem::path& path, const Forks& fixture) {
    {
        Capture capture;
        Node node(path, params, ChainstateMode::persistent_branches);
        node.accept_block(fixture.funding, now);
        sql(capture.get(), "UPDATE verified SET tag=zeroblob(48)");
        rejects("live root authentication failure rejects block", [&] { node.accept_block(fixture.a2, now); });
        rejects("failed authority requires reopen even for metadata access", [&] { (void)node.chain(); });
        Database db(path);
        require(db.scalar("SELECT count(*) FROM blocks") == 1 &&
                db.scalar("SELECT count(*) FROM branch_roots") == 1,
                "root corruption does not publish a new block");
    }
    Node node(path, params);
    require(node.accept_block(fixture.a2, now).added, "reopen derives authority from canonical history");
    node.verify();
}
} // namespace

int main() {
    try {
        require_crypto();
        corruption();
        long_history();
        TemporaryDirectory temp;
        const Forks fixture(KeyPair::generate(), KeyPair::generate());
        publication_failure(temp.path / "publication", fixture);
        live_corruption(temp.path / "live-corruption", fixture);
        std::cout << "root authority: " << checks << " checks passed\n";
        return 0;
    } catch (const std::exception& error) {
        std::cerr << error.what() << '\n';
        return 1;
    }
}
