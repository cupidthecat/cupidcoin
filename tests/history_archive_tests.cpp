// Copyright (c) 2026 The CupidCoin developers. Distributed under the MIT license.
#include "cupid/history_archive.hpp"
#include "history_archive_hooks.hpp"
#include "branch_support.hpp"
#include <iostream>
#include <limits>
#include <sys/stat.h>
#include <sys/wait.h>

namespace {
using namespace branch_test;
namespace fs = std::filesystem;
using history_archive_testing::Event;
constexpr std::size_t HEADER = 224;
constexpr std::size_t PREFIX = 52;
constexpr std::size_t FOOTER = 56;
constexpr std::size_t FIXTURE_LIMIT = 1'048'576;
constexpr std::array<Byte, 8> FOOTER_MAGIC{'C','U','P','H','E','N','D','1'};

void compare_nodes(const Node& source, const Node& restored) {
    const auto& expected = source.chain();
    const auto& actual = restored.chain();
    require(actual.tip() == expected.tip() && actual.work() == expected.work() &&
                actual.ledger() == expected.ledger() &&
                actual.arrival_order() == expected.arrival_order(),
            "restored complete index and selected ledger match the source");
    for (const auto& id : expected.arrival_order()) {
        require(encode_block(restored.block(id)) == encode_block(source.block(id)) &&
                    *actual.delta(id) == *expected.delta(id) &&
                    actual.entry(id).work == expected.entry(id).work,
                "every active and inactive body and reversible state matches");
    }
}

HistoryArchiveReport signed_forks(const fs::path& root, const KeyPair& alice, const KeyPair& bob) {
    const auto archive = root / "complete.archive";
    const auto target = root / "restored";
    const Forks fixture(alice, bob);
    Node source(root / "source", params);
    fixture.before_win(source);
    source.accept_block(fixture.b5, now);
    const auto before = source.chain().ledger();
    const auto pending = encoded(source.pending());
    require(!pending.empty(), "source contains pending transactions outside chain archive");
    write_file_new(source.directory() / "wallet-fixture", Bytes{1, 2, 3});
    const auto report = export_history_archive(source, archive);
    require(report.block_records == 8 && report.tip == id(fixture.b5) &&
                report.block_records > source.chain().tip_header().height,
            "archive identity includes inactive branches and selected cumulative work");
    std::uint64_t body_bytes = 0, largest = 0;
    for (const auto& block : source.chain().arrival_order()) {
        const auto size = encode_block(source.block(block)).size();
        body_bytes += size;
        largest = std::max(largest, static_cast<std::uint64_t>(size));
    }
    require(report.body_bytes == body_bytes && report.largest_body_bytes == largest &&
                report.archive_bytes == fs::file_size(archive) &&
                report.archive_bytes == HEADER + FOOTER + 8 * PREFIX + body_bytes,
            "archive byte accounting agrees with actual canonical bodies and file length");
    require(source.chain().ledger() == before && encoded(source.pending()) == pending,
            "export preserves live selected and pending state");
    require(verify_history_archive(archive, params, report.commitment) == report,
            "independent full replay reproduces the exported commitment");
    const auto scratch = root / "disk-verification";
    fs::create_directory(scratch);
    require(verify_history_archive_disk(archive, params, scratch, report.commitment) == report &&
                fs::is_empty(scratch),
            "disk-backed full replay reproduces the report and removes its scratch store");
    const auto supply = audit_history_supply(archive, params, report.commitment, scratch);
    require(supply.history == report && supply.selected_height == 5 && supply.utxos == 8 &&
                supply.scheduled_subsidy == 250 * COIN && supply.unclaimed_reward == 0 &&
                supply.utxo_value == 250 * COIN && fs::is_empty(scratch),
            "supply follows the winning branch and cancels same-block spends");
    require(verify_history_archive_disk(archive, params, scratch) == report && fs::is_empty(scratch),
            "unbound disk verification still checks the complete archive");
    std::vector<HistoryArchiveLocation> locations;
    require(verify_history_archive_locations(archive, params, report.commitment,
                [&](const HistoryArchiveLocation& location) { locations.push_back(location); }) == report,
            "location verification reproduces the complete source-bound archive");
    require(locations.size() == source.chain().arrival_count(),
            "locations cover active and inactive arrivals");
    std::size_t disk_locations = 0;
    require(verify_history_archive_locations_disk(archive, params, scratch, report.commitment,
                [&](const HistoryArchiveLocation& location) {
                    const auto& expected = locations.at(disk_locations++);
                    require(location.offset == expected.offset && location.id == expected.id &&
                                location.body_hash == expected.body_hash,
                            "disk replay reports the same independently verified location");
                }) == report && disk_locations == locations.size() && fs::is_empty(scratch),
            "disk replay streams all locations in arrival order without retaining its workspace");
    rejects("disk location callback failure discards scratch state", [&] {
        verify_history_archive_locations_disk(archive, params, scratch, report.commitment,
            [](const HistoryArchiveLocation&) { throw Error("visitor stopped"); });
    }, "visitor stopped");
    require(fs::is_empty(scratch), "visitor failure leaves no scratch store");
    std::uint64_t offset = HEADER;
    for (std::size_t i = 0; i < locations.size(); ++i) {
        const auto& location = locations[i];
        const auto expected_id = source.chain().arrival_id(i);
        const auto expected_hash = source.chain().entry(expected_id).body_hash;
        const auto body = encode_block(source.block(expected_id));
        require(location.offset == offset && location.id == expected_id && location.body_hash == expected_hash,
                "verified location matches canonical record boundary and independently known identity");
        require(encode_block(read_history_archive_body(archive, params, location.offset,
                    expected_id, expected_hash)) == body,
                "direct recovery returns canonical active or inactive body");
        offset += PREFIX + body.size();
    }
    require(offset + FOOTER == report.archive_bytes, "location coverage reaches the footer exactly");
    const auto first = locations.front();
    const auto second = locations[1];
    rejects("wrong location cannot recover a different block", [&] {
        read_history_archive_body(archive, params, second.offset, first.id, first.body_hash);
    });
    rejects("body checksum alone cannot authorize the wrong block ID", [&] {
        read_history_archive_body(archive, params, first.offset, second.id, first.body_hash);
    });
    rejects("wrong independently retained checksum", [&] {
        read_history_archive_body(archive, params, first.offset, first.id, second.body_hash);
    });
    for (const auto invalid_offset : {std::uint64_t{0}, report.archive_bytes - FOOTER,
                                      std::numeric_limits<std::uint64_t>::max()}) {
        rejects("invalid archive record offset", [&] {
            read_history_archive_body(archive, params, invalid_offset, first.id, first.body_hash);
        });
    }
    rejects("direct recovery from a different profile", [&] {
        read_history_archive_body(archive, private_test_params(), first.offset, first.id, first.body_hash);
    }, "different consensus parameters");
    require(restore_history_archive(archive, target, params, report.commitment) == report,
            "restore independently verifies the archive and staged store");
    const auto disk_target = root / "disk-restored";
    require(restore_history_archive_disk(archive, disk_target, params, report.commitment) == report,
            "disk restore independently verifies and publishes the same history");
    const auto disk_export = root / "disk-export.archive";
    rejects("disk export refuses an unactivated source", [&] {
        export_history_archive_disk(target, params, disk_export, scratch);
    });
    require(!fs::exists(disk_export) && fs::is_empty(scratch),
            "unactivated source never publishes an archive");
    require(export_history_archive_disk(disk_target, params, disk_export, scratch) == report &&
                read_file(disk_export, FIXTURE_LIMIT) == read_file(archive, FIXTURE_LIMIT) &&
                fs::is_empty(scratch),
            "indexed export preserves signed competing branches, exact bytes and the complete source commitment");
    rejects("indexed export never replaces an existing archive", [&] {
        export_history_archive_disk(disk_target, params, disk_export, scratch);
    }, "already exists");
    require(read_file(disk_export, FIXTURE_LIMIT) == read_file(archive, FIXTURE_LIMIT),
            "existing archive remains byte-identical");
    {
        Node restored(target, params);
        Node disk_restored(disk_target, params, ChainstateMode::indexed_metadata, {}, unix_time, std::nullopt, true);
        require(disk_restored.persistent_branches() && disk_restored.chain().disk_selected() &&
                    disk_restored.chain().indexed_metadata() && disk_restored.pending().empty() &&
                    disk_restored.chain().same_arrivals(source.chain()),
                "disk restore can reopen in combined indexed mode without a migration");
        disk_restored.compare_replayed_state(source.chain());
        for (const auto& id : source.chain().arrival_order()) {
            require(encode_block(disk_restored.block(id)) == encode_block(source.block(id)) &&
                        *disk_restored.chain().delta(id) == *source.chain().delta(id),
                    "disk restore retains each exact active and inactive body and undo");
        }
        compare_nodes(source, restored);
        require(restored.pending().empty() && !fs::exists(target / "wallet-fixture") &&
                    !fs::exists(target / "mempool.dat") &&
                    fs::file_size(target / "blocks.log") == 64,
                "restore excludes wallets and pending state and retains no duplicate legacy body log");
        restored.verify();
        for (const auto* block : {&fixture.a5, &fixture.a6}) {
            source.accept_block(*block, now);
            restored.accept_block(*block, now);
            disk_restored.accept_block(*block, now);
        }
        require(restored.chain().tip() == id(fixture.a6),
                "restored inactive history remains eligible to become selected");
        compare_nodes(source, restored);
        restored.verify();
        disk_restored.compare_replayed_state(source.chain());
        require(disk_restored.chain().tip() == id(fixture.a6), "disk-restored branch can win a later reorganization");
        disk_restored.verify();
    }
    const auto bytes = read_file(archive, FIXTURE_LIMIT);
    rejects("existing archive is never replaced", [&] { export_history_archive(source, archive); },
            "already exists");
    rejects("existing restore directory is never replaced", [&] {
        restore_history_archive(archive, target, params, report.commitment);
    }, "already exists");
    rejects("disk restore never replaces an existing directory", [&] {
        restore_history_archive_disk(archive, disk_target, params, report.commitment);
    }, "already exists");
    require(read_file(archive, FIXTURE_LIMIT) == bytes, "existing archive survives failed replacement");

    // A valid archive can intentionally omit losing history yet retain the same
    // selected tip and work. Only an independently saved commitment identifies
    // the exact source history, including all inactive records and arrival order.
    const auto subset = root / "subset.archive";
    {
        Node incomplete(root / "subset-source", params);
        for (const auto* block : {&fixture.funding, &fixture.b2, &fixture.b3, &fixture.b4, &fixture.b5})
            incomplete.accept_block(*block, now);
        const auto smaller = export_history_archive(incomplete, subset);
        require(smaller.tip == report.tip && smaller.work == report.work &&
                    smaller.commitment != report.commitment &&
                    verify_history_archive(subset, params) == smaller,
                "valid selected history alone does not establish source completeness");
    }
    rejects("valid omitted branches fail source binding", [&] {
        verify_history_archive(subset, params, report.commitment);
    }, "expected export commitment");
    rejects("restore cannot publish a valid but wrong source", [&] {
        restore_history_archive(subset, root / "subset-target", params, report.commitment);
    }, "expected export commitment");
    require(!fs::exists(root / "subset-target"), "wrong commitment leaves no published directory");
    rejects("disk restore rejects a valid archive missing accepted branches", [&] {
        restore_history_archive_disk(subset, root / "disk-subset-target", params, report.commitment);
    }, "expected export commitment");
    require(!fs::exists(root / "disk-subset-target"), "disk restore publishes nothing on a wrong commitment");
    return report;
}

void audit_underclaims(const fs::path& root, const KeyPair& alice) {
    Node source(root / "underclaim-source", params);
    const auto funding = candidate(source.chain().tip_header(), alice.owner(), 31, {}, 0,
        std::vector<Amount>{50 * COIN - COIN / 4});
    const auto& first_reward = funding.transactions.front();
    const auto payment = spend(point(first_reward), coin(first_reward, 1), alice, alice.owner(), COIN);
    const auto second = candidate(funding.header, alice.owner(), 32, {payment}, COIN,
        std::vector<Amount>{50 * COIN + COIN / 2});
    const auto next = spend(point(payment), coin(payment, 2), alice, alice.owner(), COIN / 4);
    const auto third = candidate(second.header, alice.owner(), 33, {next}, COIN / 4, std::vector<Amount>{});
    for (const auto* block : {&funding, &second, &third}) source.accept_block(*block, now);
    const auto archive = root / "underclaim.archive";
    const auto history = export_history_archive(source, archive);
    const auto audit = audit_history_supply(archive, params, history.commitment);
    require(audit.history == history && audit.selected_height == 3 && audit.utxos == 2 &&
                audit.scheduled_subsidy == 150 * COIN && audit.unclaimed_reward == 51 * COIN &&
                audit.utxo_value == 99 * COIN,
            "supply reconciles partial claims and a block whose empty coinbase reduces live value");
}

void corruptions(const fs::path& root, const HistoryArchiveReport& report) {
    const auto archive = root / "complete.archive";
    const auto original = read_file(archive, FIXTURE_LIMIT);
    std::vector<HistoryArchiveLocation> locations;
    verify_history_archive_locations(archive, params, report.commitment,
        [&](const HistoryArchiveLocation& location) { locations.push_back(location); });
    const auto first = locations.front();
    const auto second = locations[1];
    const auto recover_first = [&](const fs::path& path) {
        return read_history_archive_body(path, params, first.offset, first.id, first.body_hash);
    };
    auto changed = original;
    changed[first.offset + PREFIX + 20] ^= 1;
    const auto bad_first = root / "direct-bad-first.archive";
    write_file_new(bad_first, changed);
    rejects("direct recovery rejects corrupt requested bytes", [&] { recover_first(bad_first); }, "checksum");
    const auto reframed_hash = block_body_checksum(std::span<const Byte>(changed).subspan(
        static_cast<std::size_t>(first.offset + PREFIX),
        static_cast<std::size_t>(second.offset - first.offset - PREFIX)));
    std::copy(reframed_hash.begin(), reframed_hash.end(), changed.begin() + static_cast<std::ptrdiff_t>(first.offset + 4));
    const auto reframed = root / "direct-reframed.archive";
    write_file_new(reframed, changed);
    rejects("locally recomputed checksum cannot replace independently retained identity", [&] {
        recover_first(reframed);
    }, "independently retained checksum");
    const auto last = locations.back();
    const auto remaining = report.archive_bytes - FOOTER - last.offset - PREFIX;
    for (const auto length : {std::uint64_t{0}, std::uint64_t{MAX_BLOCK_BYTES} + 1, remaining + 1}) {
        changed = original;
        Bytes size_field;
        append_integer(size_field, length, 4);
        std::copy(size_field.begin(), size_field.end(), changed.begin() + static_cast<std::ptrdiff_t>(last.offset));
        const auto bad_length = root / ("direct-length-" + std::to_string(length) + ".archive");
        write_file_new(bad_length, changed);
        rejects("direct recovery bounds requested record length before allocation", [&] {
            read_history_archive_body(bad_length, params, last.offset, last.id, last.body_hash);
        }, "body length");
    }
    changed = original;
    changed[second.offset + PREFIX + 20] ^= 1;
    const auto bad_second = root / "direct-bad-second.archive";
    write_file_new(bad_second, changed);
    require(encode_block(recover_first(bad_second)) == encode_block(recover_first(archive)),
            "direct recovery of independently known bytes does not depend on unrelated records");
    std::size_t tentative = 0;
    rejects("a location stream must not be published after failed replay", [&] {
        verify_history_archive_locations(bad_second, params, report.commitment,
            [&](const HistoryArchiveLocation&) { ++tentative; });
    }, "checksum");
    require(tentative == 1, "a later failure can invalidate a partially built location index");
    const auto scratch = root / "disk-verification";
    tentative = 0;
    rejects("disk replay rejects a later corrupt record", [&] {
        verify_history_archive_locations_disk(bad_second, params, scratch, report.commitment,
            [&](const HistoryArchiveLocation&) { ++tentative; });
    }, "checksum");
    require(tentative == 1 && fs::is_empty(scratch),
            "failed disk replay removes scratch and cannot certify a partial location stream");
    rejects("disk replay rejects wrong source commitment", [&] {
        verify_history_archive_disk(archive, params, scratch, Hash{});
    }, "expected export commitment");
    require(fs::is_empty(scratch), "wrong commitment removes the scratch store");
    rejects("location verification rejects wrong expected commitment", [&] {
        verify_history_archive_locations(archive, params, Hash{}, [](const HistoryArchiveLocation&) {});
    }, "expected export commitment");
    const auto corrupt = [&](std::string_view name, Bytes bytes, std::string_view reason) {
        const auto path = root / (std::string(name) + ".archive");
        write_file_new(path, bytes);
        rejects(name, [&] { verify_history_archive(path, params); }, reason);
        const auto target = root / (std::string(name) + "-target");
        rejects(name, [&] { restore_history_archive(path, target, params, report.commitment); }, reason);
        require(!fs::exists(target) && read_file(path, FIXTURE_LIMIT) == bytes,
                "failed verification/restore preserves input and publishes nothing");
    };
    auto damaged = original;
    damaged[0] ^= 1;
    corrupt("bad-magic", damaged, "version");
    damaged = original;
    std::fill_n(damaged.begin() + 104, 8, 0xff);
    corrupt("untrusted-count", damaged, "record count");
    damaged = original;
    std::fill_n(damaged.begin() + HEADER, 4, 0xff);
    corrupt("untrusted-length", damaged, "body length");
    damaged = original;
    damaged[HEADER + PREFIX + 20] ^= 1;
    corrupt("body-corruption", damaged, "checksum");
    damaged = original;
    damaged.back() ^= 1;
    corrupt("footer-corruption", damaged, "final commitment");
    damaged = original;
    damaged.pop_back();
    corrupt("short-footer", damaged, "body length");
    damaged = original;
    damaged.push_back(0);
    corrupt("trailing-data", damaged, "trailing");
    auto different = params;
    ++different.coinbase_maturity;
    rejects("same genesis different maturity", [&] { verify_history_archive(archive, different); },
            "different consensus parameters");
    rejects("wrong network", [&] { verify_history_archive(archive, private_test_params()); },
            "different consensus parameters");
    fs::create_symlink(archive, root / "linked.archive");
    rejects("symlink archive input", [&] { verify_history_archive(root / "linked.archive", params); });
    require(::mkfifo((root / "fifo.archive").c_str(), 0600) == 0, "create nonregular archive fixture");
    rejects("nonregular archive input", [&] { verify_history_archive(root / "fifo.archive", params); },
            "regular file");
    require(read_file(archive, FIXTURE_LIMIT) == original, "all failing operations preserve original history");
}

// Deliberately reframe a consensus-invalid block with correct length, digest,
// header commitment and trailer. Framing checks alone must not accept it.
void forged_signature(const fs::path& root, const KeyPair& alice, const KeyPair& bob) {
    const Forks fixture(alice, bob);
    const auto good = root / "signed.archive";
    {
        Node node(root / "signed-source", params);
        node.accept_block(fixture.funding, now);
        node.accept_block(fixture.a2, now);
        export_history_archive(node, good);
    }
    auto invalid = fixture.a2;
    invalid.transactions[1].inputs[0].signature[0] ^= 1;
    remine(invalid);
    auto frame = read_file(good, FIXTURE_LIMIT);
    frame.resize(HEADER);
    const auto invalid_id = id(invalid);
    std::copy(invalid_id.begin(), invalid_id.end(), frame.begin() + 112);
    auto commitment = tagged_hash("CupidCoin/history-header/v1", frame);
    for (const auto* block : std::array<const Block*, 2>{&fixture.funding, &invalid}) {
        const auto body = encode_block(*block);
        Bytes prefix;
        append_integer(prefix, body.size(), 4);
        const auto hash = block_body_checksum(body);
        prefix.insert(prefix.end(), hash.begin(), hash.end());
        commitment = tagged_hash_parts("CupidCoin/history-record/v1", {commitment, prefix});
        frame.insert(frame.end(), prefix.begin(), prefix.end());
        frame.insert(frame.end(), body.begin(), body.end());
    }
    frame.insert(frame.end(), FOOTER_MAGIC.begin(), FOOTER_MAGIC.end());
    frame.insert(frame.end(), commitment.begin(), commitment.end());
    const auto bad = root / "forged.archive";
    write_file_new(bad, frame);
    rejects("fully checksummed invalid signature", [&] { verify_history_archive(bad, params, commitment); },
            "signature");
    rejects("disk replay verifies signatures even with correct framing", [&] {
        verify_history_archive_disk(bad, params, root / "disk-verification", commitment);
    }, "signature");
    require(fs::is_empty(root / "disk-verification"), "invalid signature leaves no scratch store");
    rejects("restore validates signatures before publication", [&] {
        restore_history_archive(bad, root / "forged-target", params, commitment);
    }, "signature");
    require(!fs::exists(root / "forged-target"), "invalid signed history remains unpublished");
    rejects("disk restore validates signatures before publication", [&] {
        restore_history_archive_disk(bad, root / "disk-forged-target", params, commitment);
    }, "signature");
    require(!fs::exists(root / "disk-forged-target"), "invalid signed history cannot publish a disk store");

    // Even trusted local cache damage that survives normal structural checks
    // cannot be exported as a verified source when replay differs.
    const auto damaged = root / "damaged-source";
    {
        Node source(damaged, params);
        fixture.before_win(source);
    }
    {
        Database database(damaged);
        const auto block = id(fixture.b3);
        auto delta = fixture.deltas.at(block);
        ++delta.spent.begin()->second.output.amount;
        const auto undo = stored_delta(delta);
        const auto work = database.bytes("SELECT work FROM blocks WHERE id=" + blob(block));
        const auto hash = tagged_hash_parts("CupidCoin/chainstate-record/v1", {block, work, undo});
        database.execute("UPDATE blocks SET undo=" + blob(undo) + ",state_hash=" + blob(hash) +
                         " WHERE id=" + blob(block));
    }
    Node source(damaged, params);
    rejects("source undo disagreement", [&] {
        export_history_archive(source, root / "bad-source.archive");
    }, "source block index");
    require(!fs::exists(root / "bad-source.archive"), "invalid source never gets a published archive");
}

void deep_disk_replay(const fs::path& root, const KeyPair& owner) {
    constexpr std::uint64_t depth = 32;
    const auto archive = root / "deep.archive";
    const auto scratch = root / "disk-verification";
    Node source(root / "deep-source", params);
    const auto funding = candidate(genesis_block(params).header, owner.owner(), 1);
    source.accept_block(funding, now);
    const auto extend = [&](Node& node, BlockHeader parent, Transaction previous, std::uint64_t salt,
                            std::uint64_t count) {
        for (std::uint64_t i = 0; i < count; ++i) {
            const auto tx = spend(point(previous), coin(previous, parent.height), owner, owner.owner(), 1000);
            const auto block = candidate(parent, owner.owner(), salt + i, {tx}, 1000);
            require(node.accept_block(block, now).added, "signed fork extension is accepted");
            parent = block.header;
            previous = tx;
        }
        return std::pair{parent, previous};
    };
    const auto a = extend(source, funding.header, funding.transactions.front(), 100, depth);
    require(source.chain().tip() == block_id(a.first), "first deep branch is selected");
    const auto b = extend(source, funding.header, funding.transactions.front(), 200, depth + 1);
    require(source.chain().tip() == block_id(b.first), "longer deep fork wins");
    const auto winner = extend(source, a.first, a.second, 300, 2);
    require(source.chain().tip() == block_id(winner.first), "original deep branch wins again");
    const auto report = export_history_archive(source, archive);
    require(report.block_records == 2 * depth + 4 && report.tip == block_id(winner.first),
            "deep archive retains all signed blocks and both reorganizations");
    std::size_t index = 0;
    require(verify_history_archive_locations_disk(archive, params, scratch, report.commitment,
                [&](const HistoryArchiveLocation& location) {
                    const auto expected = source.chain().arrival_id(index++);
                    require(location.id == expected && location.body_hash == source.chain().entry(expected).body_hash,
                            "deep disk replay identifies every active and inactive record");
                }) == report && index == report.block_records && fs::is_empty(scratch),
            "disk replay agrees with the independently checked resident export across deep forks");

    const auto target = root / "deep-omission-recovery";
    require(restore_history_archive(archive, target, params, report.commitment) == report,
            "deep omission fixture starts with the exact exported arrival order");
    { Node node(target, params, ChainstateMode::persistent_branches); }
    { Node node(target, params, ChainstateMode::block_metadata); }
    RestartAnchor anchor;
    {
        Node node(target, params, ChainstateMode::separate_bodies);
        anchor = node.restart_anchor();
    }
    const auto omitted_active = source.chain().arrival_id(1);
    const auto omitted_inactive = source.chain().arrival_id(depth + 1);
    require(source.chain().is_active(omitted_active) && !source.chain().is_active(omitted_inactive),
            "recovery fixture omits a signed body from each branch");
    {
        Database db(target);
        for (const auto ordinal : {std::uint64_t{1}, depth + 1}) {
            const auto arrival = ordinal + 1;
            const auto id = source.chain().arrival_id(static_cast<std::size_t>(ordinal));
            const auto checksum = source.chain().entry(id).body_hash;
            std::array<Byte, 8> encoded_arrival{};
            for (std::size_t i = 0; i < encoded_arrival.size(); ++i)
                encoded_arrival[i] = static_cast<Byte>(arrival >> (8 * i));
            const auto marker = tagged_hash_parts("CupidCoin/chainstate-body-omission/v1",
                                                  {encoded_arrival, id, checksum});
            db.execute("UPDATE block_bodies SET body=NULL,omitted=" + blob(marker) +
                       " WHERE arrival=" + std::to_string(arrival));
        }
        db.execute("UPDATE blocks SET state_hash=zeroblob(48) WHERE id=" + blob(omitted_inactive));
    }
    rejects("ordinary open still requires both bodies", [&] { Node node(target, params); }, "explicitly omitted");
    rejects("body-only repair cannot reuse damaged inactive undo", [&] {
        (void)restore_history_archive_omissions(archive, target, params, report.commitment);
    }, "undo checksum");
    {
        Database db(target);
        require(db.scalar("SELECT count(*) FROM block_bodies WHERE body IS NULL") == 2,
                "body-only repair rolled back both replacements");
        db.execute("DELETE FROM branch_roots WHERE block_id=" + blob(omitted_inactive));
    }
    require(restore_history_archive_omissions(archive, target, params, report.commitment,
                                             HistoryRecoveryMode::reindex) == 2,
            "one repair restores two signed bodies and rebuilds damaged branch state");
    {
        Node node(target, params);
        compare_nodes(source, node);
        require(node.restart_anchor() == anchor, "bulk recovery retains arrival and root commitments");
    }
    {
        Database db(target);
        const auto dormant = block_id(b.first);
        require(!source.chain().is_active(dormant), "branch recovery fixture has a losing parent");
        db.execute("DELETE FROM branch_nodes WHERE hash=(SELECT root FROM branch_roots WHERE block_id=" +
                   blob(dormant) + ")");
        require(sqlite3_changes(db.handle) == 1, "fixture removes the losing parent's exact root node");
    }
    const auto branch = restore_history_branch_nodes(archive, target, params, report.commitment, anchor,
                                                     block_id(funding.header), block_id(b.first));
    require(branch.replayed_blocks == depth + 1 && branch.restored_nodes == 1,
            "archived replay restores the losing parent's root without rebuilding the whole store");
    Node node(target, params, ChainstateMode::indexed_metadata, {}, unix_time, std::nullopt, true);
    const auto next_winner = extend(node, b.first, b.second, 400, 2);
    require(node.chain().tip() == block_id(next_winner.first) && node.chain().is_active(omitted_inactive) &&
                !node.chain().is_active(omitted_active) && node.chain().arrival_count() == report.block_records + 2,
            "indexed node reorganizes beyond both recovered bodies using ordinary validation");
    node.verify();
}

void scratch_identity(const fs::path& root, const HistoryArchiveReport& report) {
    const auto scratch = root / "scratch-identity";
    const auto moved = root / "scratch-moved";
    const auto archive = root / "complete.archive";
    const auto original = read_file(archive, FIXTURE_LIMIT);
    const Bytes sentinel_bytes{1, 2, 3};
    fs::create_directory(scratch);
    fs::path sentinel;
    std::uint64_t seen = 0;
    rejects("changed scratch pathname cannot report successful verification", [&] {
        verify_history_archive_locations_disk(archive, params, scratch, report.commitment,
            [&](const HistoryArchiveLocation&) {
                if (++seen != report.block_records) return;
                const auto stage = fs::directory_iterator(scratch)->path();
                const auto name = stage.filename();
                fs::create_symlink(archive, stage / "unrelated-link");
                fs::rename(scratch, moved);
                fs::create_directory(scratch);
                fs::create_directory(scratch / name);
                sentinel = scratch / name / "unrelated-file";
                write_file_new(sentinel, sentinel_bytes);
            });
    }, "staging directory changed");
    require(seen == report.block_records && fs::is_empty(moved),
            "failure cleans the actual scratch directory through its original parent descriptor");
    require(read_file(sentinel, FIXTURE_LIMIT) == sentinel_bytes &&
                read_file(archive, FIXTURE_LIMIT) == original,
            "cleanup preserves replacement directory contents and does not follow symlinks");
}

Event stop_at = Event::before_publish;
void interrupt(Event event) {
    if (event == stop_at) ::_exit(77);
}
template<class Action> void crash(Event event, Action action) {
    const auto pid = ::fork();
    if (pid < 0) throw Error("cannot fork crash fixture");
    if (pid == 0) {
        stop_at = event;
        history_archive_testing::set_event_hook(interrupt);
        try { action(); }
        catch (...) { ::_exit(78); }
        ::_exit(79);
    }
    int status = 0;
    require(::waitpid(pid, &status, 0) == pid && WIFEXITED(status) && WEXITSTATUS(status) == 77,
            "child reached exact interrupted-publication boundary");
}
void interruptions(const fs::path& root, const HistoryArchiveReport& report) {
    const auto original = root / "complete.archive";
    const auto source_path = root / "source";
    std::optional<HistoryArchiveLocation> first;
    verify_history_archive_locations(original, params, report.commitment,
        [&](const HistoryArchiveLocation& location) { if (!first) first = location; });
    require(first.has_value(), "interruption fixture contains a verified body location");
    const auto expected_body = encode_block(read_history_archive_body(original, params,
        first->offset, first->id, first->body_hash));
    for (const auto event : {Event::before_publish, Event::after_publish}) {
        const auto name = root / ("crash-body-" + std::to_string(static_cast<int>(event)));
        crash(event, [&] {
            recover_history_archive_body(original, params, first->offset, first->id, first->body_hash, name);
        });
        require(fs::exists(name) == (event == Event::after_publish),
                "recovered body appears only after exclusive publication");
        if (fs::exists(name))
            require(read_file(name, FIXTURE_LIMIT) == expected_body, "published body is complete after interruption");
    }
    for (const auto event : {Event::archive_written, Event::before_publish, Event::after_publish}) {
        const auto name = root / ("crash-export-" + std::to_string(static_cast<int>(event)));
        crash(event, [&] {
            Node source(source_path, params);
            export_history_archive(source, name);
        });
        require(fs::exists(name) == (event == Event::after_publish),
                "export final name appears only after verified exclusive publication");
        if (fs::exists(name)) (void)verify_history_archive(name, params);
    }
    const auto indexed_source = root / "crash-indexed-source";
    restore_history_archive_disk(original, indexed_source, params, report.commitment);
    const auto scratch = root / "crash-indexed-scratch";
    fs::create_directory(scratch);
    for (const auto event : {Event::archive_written, Event::before_publish, Event::after_publish}) {
        const auto name = root / ("crash-disk-export-" + std::to_string(static_cast<int>(event)));
        crash(event, [&] { export_history_archive_disk(indexed_source, params, name, scratch); });
        require(fs::exists(name) == (event == Event::after_publish),
                "indexed export publishes only after verified replay and scratch cleanup");
        if (fs::exists(name))
            require(verify_history_archive(name, params, report.commitment) == report,
                    "published interrupted indexed export is complete");
    }
    require(fs::is_empty(scratch), "indexed export closed its disposable verification store before publication");
    for (const auto event : {Event::restore_block_committed, Event::before_publish, Event::after_publish}) {
        const auto name = root / ("crash-restore-" + std::to_string(static_cast<int>(event)));
        crash(event, [&] { restore_history_archive(original, name, params, report.commitment); });
        require(fs::exists(name) == (event == Event::after_publish),
                "restore final name appears only after verified exclusive publication");
        if (fs::exists(name)) {
            Node restored(name, params);
            require(restored.chain().tip() == report.tip &&
                        restored.chain().arrival_order().size() == report.block_records,
                    "published interrupted restore contains complete accepted history");
            restored.verify();
        }
    }
    for (const auto event : {Event::restore_block_committed, Event::before_publish, Event::after_publish}) {
        const auto name = root / ("crash-disk-restore-" + std::to_string(static_cast<int>(event)));
        crash(event, [&] { restore_history_archive_disk(original, name, params, report.commitment); });
        require(fs::exists(name) == (event == Event::after_publish),
                "disk restore final name appears only after verified exclusive publication");
        if (fs::exists(name)) {
            Node restored(name, params, ChainstateMode::indexed_metadata, {}, unix_time, std::nullopt, true);
            require(restored.chain().tip() == report.tip && restored.chain().arrival_count() == report.block_records,
                    "published interrupted disk restore contains complete accepted history");
            restored.verify();
        }
    }
    require(verify_history_archive(original, params, report.commitment) == report,
            "interruptions do not change the authoritative archive");
}

fs::path collision;
bool collide_directory = false;
void race_destination(Event event) {
    if (event != Event::before_publish) return;
    if (collide_directory) {
        require(::mkdir(collision.c_str(), 0700) == 0, "simulate concurrent empty destination");
    } else {
        write_file_new(collision, Bytes{9, 8, 7});
    }
}
class HookScope {
public:
    explicit HookScope(void (*hook)(Event)) { history_archive_testing::set_event_hook(hook); }
    ~HookScope() { history_archive_testing::set_event_hook(nullptr); }
};
void publication_races(const fs::path& root, const HistoryArchiveReport& report) {
    {
        const auto archive = root / "complete.archive";
        std::optional<HistoryArchiveLocation> first;
        verify_history_archive_locations(archive, params, report.commitment,
            [&](const HistoryArchiveLocation& location) { if (!first) first = location; });
        require(first.has_value(), "publication collision fixture contains a verified location");
        collision = root / "race-body";
        collide_directory = false;
        HookScope hook(race_destination);
        rejects("body recovery collision after preflight", [&] {
            recover_history_archive_body(archive, params, first->offset, first->id, first->body_hash, collision);
        }, "exclusively publish");
        require(read_file(collision, 3) == Bytes{9, 8, 7},
                "exclusive recovery preserves concurrently created destination");
    }
    {
        Node source(root / "source", params);
        collision = root / "race-export.archive";
        collide_directory = false;
        HookScope hook(race_destination);
        rejects("archive publication collision after preflight", [&] {
            export_history_archive(source, collision);
        }, "exclusively publish");
        require(read_file(collision, 3) == Bytes{9, 8, 7},
                "exclusive publication preserves concurrently created archive");
    }
    {
        collision = root / "race-restore";
        collide_directory = true;
        HookScope hook(race_destination);
        rejects("restore publication collision after preflight", [&] {
            restore_history_archive(root / "complete.archive", collision, params, report.commitment);
        }, "exclusively publish");
        require(fs::is_empty(collision), "exclusive publication preserves concurrently created empty directory");
    }
}

fs::path damaged_stage_parent;
Hash damaged_branch{};
LedgerDelta damaged_undo;
bool resident_readback = true;
void damage_readback(Event event) {
    if (event != Event::restore_replay_finished) return;
    fs::path stage;
    for (const auto& entry : fs::directory_iterator(damaged_stage_parent)) {
        if (entry.is_directory() && entry.path().filename().string().starts_with(".cupid-history-")) {
            require(stage.empty(), "only one active restore staging directory");
            stage = entry.path();
        }
    }
    require(!stage.empty(), "restore reached closed staging database");
    {
        Database database(stage);
        const auto undo = stored_delta(damaged_undo);
        const auto work = database.bytes("SELECT work FROM blocks WHERE id=" + blob(damaged_branch));
        const auto checksum = tagged_hash_parts("CupidCoin/chainstate-record/v1",
                                                {damaged_branch, work, undo});
        database.execute("UPDATE blocks SET undo=" + blob(undo) + ",state_hash=" + blob(checksum) +
                         " WHERE id=" + blob(damaged_branch));
    }
    // Demonstrate that the altered inactive undo is structurally acceptable to
    // ordinary cached startup. The restore's independently captured digest
    // must still reject it before publishing the directory.
    if (resident_readback) {
        Node reopened(stage, params);
        require(*reopened.chain().delta(damaged_branch) == damaged_undo,
                "checksummed inactive undo survives ordinary cached load");
    }
}
void persisted_readback_damage(const fs::path& root, const HistoryArchiveReport& report) {
    // Recover the actual losing branch from the original source. It has since
    // extended A, so use the recorded archive's restored B-tip fixture instead.
    const auto base = root / "readback-source";
    restore_history_archive(root / "complete.archive", base, params, report.commitment);
    {
        Node source(base, params);
        for (const auto& id : source.chain().arrival_order()) {
            if (!source.chain().is_active(id) && !source.chain().delta(id)->spent.empty()) {
                damaged_branch = id;
                damaged_undo = *source.chain().delta(id);
                break;
            }
        }
    }
    require(!damaged_undo.spent.empty(), "inactive signed undo is available for readback fault");
    ++damaged_undo.spent.begin()->second.output.amount;
    damaged_stage_parent = root;
    const auto target = root / "damaged-readback-target";
    HookScope hook(damage_readback);
    rejects("checksummed derived state changed between replay and readback", [&] {
        restore_history_archive(root / "complete.archive", target, params, report.commitment);
    }, "readback disagrees");
    require(!fs::exists(target), "readback damage cannot publish a restore");
    resident_readback = false;
    const auto disk_target = root / "damaged-disk-readback-target";
    rejects("checksummed inactive undo changed before indexed readback", [&] {
        restore_history_archive_disk(root / "complete.archive", disk_target, params, report.commitment);
    });
    require(!fs::exists(disk_target), "indexed readback damage cannot publish a restore");
    resident_readback = true;
}

void empty_and_private(const fs::path& root, const KeyPair& key) {
    for (const auto& profile : {ConsensusParams{}, private_test_params()}) {
        const auto suffix = std::to_string(profile.network);
        const auto path = root / ("profile-" + suffix + ".archive");
        Node node(root / ("profile-source-" + suffix), profile);
        if (profile.network == PRIVATE_TEST_NETWORK)
            node.mine(key.owner(), profile.genesis_timestamp + 100);
        const auto report = export_history_archive(node, path);
        require(report.block_records == (profile.network == PRIVATE_TEST_NETWORK ? 1U : 0U),
                "archive supports an empty genesis-only chain and private profile");
        const auto target = root / ("profile-target-" + suffix);
        require(restore_history_archive(path, target, profile, report.commitment) == report,
                "restore preserves selected profile and genesis");
        Node reopened(target, profile);
        compare_nodes(node, reopened);
        const auto disk_target = root / ("profile-disk-target-" + suffix);
        require(restore_history_archive_disk(path, disk_target, profile, report.commitment) == report,
                "disk restore supports empty history and private profile");
        Node disk_reopened(disk_target, profile, ChainstateMode::indexed_metadata, {}, unix_time, std::nullopt, true);
        disk_reopened.compare_replayed_state(node.chain());
        if (report.block_records == 0)
            require(report.body_bytes == 0 && report.largest_body_bytes == 0 &&
                        report.archive_bytes == HEADER + FOOTER, "empty archive has only framing");
    }
}
}

int main() {
    try {
        require_crypto();
        const TemporaryDirectory temporary;
        const auto alice = KeyPair::generate(), bob = KeyPair::generate();
        const auto report = signed_forks(temporary.path, alice, bob);
        audit_underclaims(temporary.path, alice);
        corruptions(temporary.path, report);
        forged_signature(temporary.path, alice, bob);
        deep_disk_replay(temporary.path, alice);
        scratch_identity(temporary.path, report);
        publication_races(temporary.path, report);
        persisted_readback_damage(temporary.path, report);
        interruptions(temporary.path, report);
        empty_and_private(temporary.path, alice);
        std::cout << "history archive: " << checks << " checks passed\n";
        return 0;
    } catch (const std::exception& error) {
        std::cerr << error.what() << '\n';
        return 1;
    }
}
