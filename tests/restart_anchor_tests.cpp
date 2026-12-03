// Copyright (c) 2026 The CupidCoin developers. Distributed under the MIT license.
#include "branch_support.hpp"
#include <iostream>

namespace {
using namespace branch_test;

Node anchored(const std::filesystem::path& path, const RestartAnchor& anchor) {
    return Node(path, params, ChainstateMode::normal, {}, unix_time, anchor);
}

void prefix_and_suffix(const std::filesystem::path& path, const Forks& fixture) {
    RestartAnchor prefix, latest;
    {
        Node node(path, params, ChainstateMode::persistent_branches);
        fixture.before_win(node);
        prefix = node.restart_anchor();
        require(prefix.blocks == 7, "anchor includes accepted side branches and excludes genesis");
        require(node.chain().tip() == id(fixture.a4), "equal-work fork leaves original tip selected");
    }
    {
        auto node = anchored(path, prefix);
        const auto report = node.startup_storage_report();
        require(report && report->anchored_blocks == 7 && report->block_records == 0 &&
                report->body_bytes == 0 && report->undo_bytes == 0 && report->branch_roots_verified == 0,
                "exact anchor consumes no complete prefix bodies or undo records in startup replay");
        require(node.chain().ledger() == fixture.states.at(id(fixture.a4)) && node.restart_anchor() == prefix,
                "anchored selected tree matches the independent ledger and exports the same anchor");
        require(node.accept_block(fixture.b5, now).tip_changed, "winner extends an anchored side parent");
        require(node.chain().ledger() == fixture.states.at(id(fixture.b5)), "anchored reorganization publishes exact state");
        node.verify();
        latest = node.restart_anchor();
        require(latest.blocks == 8 && latest != prefix, "new winner changes the commitment");
    }
    {
        auto node = anchored(path, prefix);
        const auto report = node.startup_storage_report();
        require(report && report->anchored_blocks == 7 && report->block_records == 1 &&
                report->branch_roots_verified == 1 && report->body_bytes > 0 && report->undo_bytes > 0,
                "old anchor independently validates the appended suffix");
        require(node.restart_anchor() == latest && node.chain().ledger() == fixture.states.at(id(fixture.b5)),
                "suffix replay derives the same commitment and selected state");
        node.accept_block(fixture.a5, now);
        require(node.accept_block(fixture.a6, now).tip_changed, "anchored old parent supports reverse reorganization");
        require(node.chain().ledger() == fixture.states.at(id(fixture.a6)), "reverse reorganization is exact");
        node.verify();
    }
    {
        Node normal(path, params);
        require(normal.chain().ledger() == fixture.states.at(id(fixture.a6)), "ordinary replay agrees after anchored updates");
        latest = normal.restart_anchor();
    }
    {
        auto wrong = latest;
        wrong.digest[0] ^= 1;
        rejects("modified local anchor", [&] { (void)anchored(path, wrong); }, "anchor");
        wrong = latest;
        ++wrong.blocks;
        rejects("anchor beyond retained history", [&] { (void)anchored(path, wrong); }, "anchor");
        Database db(path);
        const auto key = blob(id(fixture.b3));
        const auto root = db.bytes("SELECT root FROM branch_roots WHERE block_id=" + key);
        db.execute("UPDATE branch_roots SET root=(SELECT root FROM branch_roots WHERE block_id=" +
                   blob(id(fixture.a3)) + ") WHERE block_id=" + key);
        rejects("valid sibling root substitution", [&] { (void)anchored(path, latest); }, "anchor");
        db.execute("UPDATE branch_roots SET root=" + blob(root) + " WHERE block_id=" + key);
        const auto undo_hash = db.bytes("SELECT state_hash FROM blocks WHERE id=" + key);
        db.execute("UPDATE blocks SET state_hash=zeroblob(48) WHERE id=" + key);
        rejects("modified undo commitment", [&] { (void)anchored(path, latest); }, "anchor");
        db.execute("UPDATE blocks SET state_hash=" + blob(undo_hash) + " WHERE id=" + key);
    }
    { auto node = anchored(path, latest); node.verify(); }
}

void deferred_and_suffix_damage(const std::filesystem::path& path, const Forks& fixture) {
    RestartAnchor prefix, full;
    {
        Node node(path, params, ChainstateMode::persistent_branches);
        node.accept_block(fixture.funding, now);
        prefix = node.restart_anchor();
        node.accept_block(fixture.a2, now);
        full = node.restart_anchor();
    }
    const auto key = blob(id(fixture.a2));
    Bytes body;
    {
        Database db(path);
        body = db.bytes("SELECT body FROM blocks WHERE id=" + key);
        auto damaged = body;
        damaged.back() ^= 1;
        db.execute("UPDATE blocks SET body=" + blob(damaged) + " WHERE id=" + key);
    }
    rejects("suffix body corruption cannot be skipped", [&] { (void)anchored(path, prefix); });
    {
        auto node = anchored(path, full);
        rejects("anchored body damage fails on first body access", [&] { (void)node.block(id(fixture.a2)); });
        rejects("independent verification checks anchored bodies", [&] { node.verify(); });
    }
    {
        Database db(path);
        db.execute("UPDATE blocks SET body=" + blob(body) + " WHERE id=" + key);
        auto undo = db.bytes("SELECT undo FROM blocks WHERE id=" + key);
        auto damaged = undo;
        damaged.back() ^= 1;
        db.execute("UPDATE blocks SET undo=" + blob(damaged) + " WHERE id=" + key);
        {
            auto node = anchored(path, full);
            rejects("anchored undo damage fails on demand", [&] { (void)node.chain().delta(id(fixture.a2)); });
        }
        db.execute("UPDATE blocks SET undo=" + blob(undo) + " WHERE id=" + key);
        db.execute("DELETE FROM coins WHERE outpoint=(SELECT outpoint FROM coins LIMIT 1)");
    }
    rejects("selected materialization must match anchored tree", [&] { (void)anchored(path, full); }, "UTXO");
    { Node repaired(path, params, ChainstateMode::reindex); repaired.verify(); }
    { auto node = anchored(path, full); node.verify(); }
}
} // namespace

int main() {
    try {
        require_crypto();
        TemporaryDirectory temp;
        const auto alice = KeyPair::generate();
        const auto bob = KeyPair::generate();
        const Forks fixture(alice, bob);
        prefix_and_suffix(temp.path / "prefix", fixture);
        deferred_and_suffix_damage(temp.path / "damage", fixture);
        const auto empty_path = temp.path / "empty";
        RestartAnchor empty;
        { Node node(empty_path, params, ChainstateMode::persistent_branches); empty = node.restart_anchor(); }
        { auto node = anchored(empty_path, empty); require(node.restart_anchor() == empty, "empty anchored state"); }
        rejects("anchor cannot initialize a missing directory", [&] { (void)anchored(temp.path / "missing", empty); });
        require(!std::filesystem::exists(temp.path / "missing"), "rejected anchor does not initialize storage");
        const auto legacy = temp.path / "legacy";
        { Node node(legacy, params); rejects("v2 cannot export anchor", [&] { (void)node.restart_anchor(); }); }
        rejects("v2 cannot use anchor", [&] { (void)anchored(legacy, empty); });
        std::cout << "restart anchor: " << checks << " checks passed\n";
        return 0;
    } catch (const std::exception& error) {
        std::cerr << error.what() << '\n';
        return 1;
    }
}
