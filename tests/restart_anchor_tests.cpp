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

void omitted_bodies(const std::filesystem::path& path, const Forks& fixture, bool indexed) {
    RestartAnchor short_prefix, full_prefix;
    {
        Node node(path, params, ChainstateMode::persistent_branches);
        node.accept_block(fixture.funding, now);
        short_prefix = node.restart_anchor();
        fixture.before_win(node);
        full_prefix = node.restart_anchor();
    }
    { Node node(path, params, ChainstateMode::block_metadata); }
    const auto allow = [&](const RestartAnchor& anchor) {
        return Node(path, params, indexed ? ChainstateMode::indexed_metadata : ChainstateMode::normal,
                    {}, unix_time, anchor, indexed, OmittedBodyPolicy::allow_anchored);
    };
    rejects("omission mode needs schema v5", [&] { (void)allow(full_prefix); }, "schema v5");
    { Node node(path, params, ChainstateMode::separate_bodies); }

    const auto missing = id(fixture.a3);
    const auto hash = block_body_checksum(encode_block(fixture.a3));
    Bytes binding{3, 0, 0, 0, 0, 0, 0, 0};
    binding.insert(binding.end(), missing.begin(), missing.end());
    binding.insert(binding.end(), hash.begin(), hash.end());
    const auto omission = tagged_hash("CupidCoin/chainstate-body-omission/v1", binding);
    {
        Database db(path);
        db.execute("UPDATE block_bodies SET body=NULL,omitted=zeroblob(48) WHERE arrival=3");
        rejects("an invalid marker is corruption", [&] { (void)allow(full_prefix); }, "omission does not match");
        db.execute("UPDATE block_bodies SET omitted=" + blob(omission) + " WHERE arrival=3");
    }
    const auto unavailable = [&](const auto& run) {
        try { run(); }
        catch (const BlockBodyUnavailable& error) {
            require(error.id == missing, "the operation reports the exact omitted block ID");
            return;
        }
        throw Error("expected an explicit body omission");
    };
    unavailable([&] { Node node(path, params); });
    unavailable([&] { (void)anchored(path, full_prefix); });
    unavailable([&] { (void)allow(short_prefix); });
    auto wrong = full_prefix;
    wrong.digest[0] ^= 1;
    rejects("an omission cannot bypass anchor authentication", [&] { (void)allow(wrong); }, "anchor");
    {
        auto node = allow(full_prefix);
        require(node.chain().tip() == id(fixture.a4) && node.restart_anchor() == full_prefix,
                "omissions preserve the validated prefix and selected tip");
        require(encode_block(node.block(id(fixture.a2))) == encode_block(fixture.a2),
                "retained bodies remain readable");
        unavailable([&] { (void)node.block(missing); });
        unavailable([&] { node.verify(); });
        const auto selected = node.chain().selected_counts();
        const auto arrivals = arrival_ids(node.chain());
        const auto pending = encoded(node.pending());
        const auto pending_file = read_file(path / "mempool.dat", MAX_MEMPOOL_BYTES);
        unavailable([&] { (void)node.accept_block(fixture.b5, now); });
        require(node.chain().tip() == id(fixture.a4) && node.chain().selected_counts() == selected &&
                arrival_ids(node.chain()) == arrivals && node.restart_anchor() == full_prefix &&
                encoded(node.pending()) == pending && read_file(path / "mempool.dat", MAX_MEMPOOL_BYTES) == pending_file,
                "a blocked reorganization publishes neither the winning block nor pending changes");

        auto bad = fixture.a3;
        bad.transactions.front().outputs.front().amount ^= 1;
        rejects("same header with changed body", [&] { (void)node.restore_omitted_body(bad); }, "commitment");
        unavailable([&] { (void)node.block(missing); });
        rejects("an unaccepted block cannot be recovered", [&] { (void)node.restore_omitted_body(fixture.b5); });
        require(node.restore_omitted_body(fixture.a3) && !node.restore_omitted_body(fixture.a3),
                "the exact body can be recovered live and retried without a rewrite");
        require(node.restart_anchor() == full_prefix && encoded(node.pending()) == pending,
                "live recovery preserves accepted history and pending policy");
        require(node.accept_block(fixture.b5, now).tip_changed, "the same winner succeeds after recovery");
        pending_is(node.pending(), {transaction_id(fixture.t), transaction_id(fixture.s)});
        node.verify();
    }
    {
        Node node(path, params);
        require(node.chain().ledger() == fixture.states.at(id(fixture.b5)),
                "ordinary replay agrees with the recovered reorganization");
        node.verify();
    }
}

void omitted_undo(const std::filesystem::path& path, const Forks& fixture, bool indexed) {
    const auto active = id(fixture.a3);
    const auto inactive = id(fixture.b3);
    const auto active_row = " WHERE id=" + blob(active);
    const auto inactive_row = " WHERE id=" + blob(inactive);
    const auto reference = fixture.before_win();
    RestartAnchor short_prefix, prefix, final_anchor;
    {
        Node node(path, params, ChainstateMode::persistent_branches);
        node.accept_block(fixture.funding, now);
        short_prefix = node.restart_anchor();
        fixture.before_win(node);
        prefix = node.restart_anchor();
    }
    { Node node(path, params, ChainstateMode::block_metadata); }
    rejects("v4 cannot enable undo omissions", [&] { Node node(path, params, ChainstateMode::undo_omissions); }, "v5");
    { Node node(path, params, ChainstateMode::separate_bodies); }
    auto db = Database(path);
    const auto active_undo = db.bytes("SELECT undo FROM blocks" + active_row);
    const auto inactive_undo = db.bytes("SELECT undo FROM blocks" + inactive_row);
    {
        Node node(path, params, ChainstateMode::undo_omissions);
        require(db.scalar("PRAGMA user_version") == 6 && node.restart_anchor() == prefix &&
                db.bytes("SELECT undo FROM blocks" + active_row) == active_undo,
                "activation preserves the restart anchor and canonical undo");
    }
    const auto active_items = reference.entry(active).undo_items();
    const std::array requested{active, inactive};
    require(Chainstate::omit_undo(path, params, prefix, requested) == requested.size(),
            "stopped omission marks both branches after validating their signed bodies");
    const auto active_marker = db.bytes("SELECT undo FROM blocks" + active_row);
    const auto open = [&](const RestartAnchor& anchor) {
        return Node(path, params, indexed ? ChainstateMode::indexed_metadata : ChainstateMode::normal,
                    {}, unix_time, anchor, indexed);
    };
    rejects("ordinary open requires retained undo", [&] { Node node(path, params); }, "undo is explicitly omitted");
    rejects("omissions outside the prefix are not used", [&] { (void)open(short_prefix); }, "undo is explicitly omitted");
    auto damaged = active_marker;
    damaged.back() ^= 1;
    db.execute("UPDATE blocks SET undo=" + blob(damaged) + active_row);
    rejects("invalid undo marker is storage damage", [&] { (void)open(prefix); }, "marker differs");
    (void)mark_undo_omitted(db, active, active_items + 1);
    rejects("recomputed marker cannot alter anchored undo count", [&] { (void)open(prefix); }, "anchor");
    db.execute("UPDATE blocks SET undo=" + blob(active_marker) + active_row);
    {
        auto node = open(prefix);
        require(node.restart_anchor() == prefix && *node.chain().delta(active) == *reference.delta(active) &&
                *node.chain().delta(inactive) == *reference.delta(inactive),
                "both branches reproduce exact decoded undo and the original restart anchor");
        const auto parent_row = " WHERE block_id=" + blob(id(fixture.a2));
        const auto parent_root = db.bytes("SELECT root FROM branch_roots" + parent_row);
        db.execute("UPDATE branch_roots SET root=(SELECT root FROM branch_roots WHERE block_id=" +
                   blob(id(fixture.b2)) + ")" + parent_row);
        rejects("undo replay cannot use a substituted parent root", [&] { (void)node.chain().delta(active); },
                "root differs");
        rejects("failed parent authentication cannot publish the winner", [&] { node.accept_block(fixture.b5, now); });
        require(db.tip() == id(fixture.a4) && !node.chain().contains(id(fixture.b5)),
                "failed recovery leaves the prior tip and arrivals in place");
        db.execute("UPDATE branch_roots SET root=" + blob(parent_root) + parent_row);
        require(node.accept_block(fixture.b5, now).tip_changed, "winning fork uses reconstructed undo on both branches");
        pending_is(node.pending(), {transaction_id(fixture.t), transaction_id(fixture.s)});
        db.ledger(fixture.states.at(id(fixture.b5)));
        node.verify();
        final_anchor = node.restart_anchor();
        require(db.bytes("SELECT undo FROM blocks" + active_row) == active_marker,
                "replaying an omitted delta on demand does not rewrite the marker");
    }
    {
        Node node(path, params, ChainstateMode::reindex);
        require(db.scalar("PRAGMA user_version") == 6 && node.restart_anchor() == final_anchor &&
                db.bytes("SELECT undo FROM blocks" + active_row) == active_undo &&
                db.bytes("SELECT undo FROM blocks" + inactive_row) == inactive_undo,
                "full reindex materializes the original undo bytes without changing the anchor");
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
        prefix_and_suffix(temp.path / "prefix", fixture);
        deferred_and_suffix_damage(temp.path / "damage", fixture);
        omitted_bodies(temp.path / "omitted", fixture, false);
        omitted_bodies(temp.path / "indexed-omitted", fixture, true);
        omitted_undo(temp.path / "omitted-undo", fixture, false);
        omitted_undo(temp.path / "indexed-omitted-undo", fixture, true);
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
