// Copyright (c) 2026 The CupidCoin developers. Distributed under the MIT license.
#include "cupid/history_archive.hpp"
#include "cupid/chainstate.hpp"
#include "cupid/crypto.hpp"
#include "cupid/network.hpp"
#include <charconv>
#include <iostream>
#include <limits>

namespace {
using namespace cupid;
void usage() {
    std::cout <<
        "Usage (offline, explicit test profile):\n"
        "  cupidcoin-history export PROFILE SOURCE-DIRECTORY ARCHIVE\n"
        "  cupidcoin-history export-disk PROFILE SOURCE-DIRECTORY ARCHIVE SCRATCH-PARENT\n"
        "  cupidcoin-history verify PROFILE ARCHIVE [EXPECTED-COMMITMENT]\n"
        "  cupidcoin-history verify-disk PROFILE ARCHIVE SCRATCH-PARENT [EXPECTED-COMMITMENT]\n"
        "  cupidcoin-history audit-supply PROFILE ARCHIVE EXPECTED-COMMITMENT\n"
        "  cupidcoin-history audit-supply-disk PROFILE ARCHIVE SCRATCH-PARENT EXPECTED-COMMITMENT\n"
        "  cupidcoin-history restore PROFILE ARCHIVE NEW-DIRECTORY EXPECTED-COMMITMENT\n"
        "  cupidcoin-history restore-disk PROFILE ARCHIVE NEW-DIRECTORY EXPECTED-COMMITMENT\n"
        "  cupidcoin-history locate PROFILE ARCHIVE EXPECTED-COMMITMENT BLOCK-ID\n"
        "  cupidcoin-history locate-disk PROFILE ARCHIVE SCRATCH-PARENT EXPECTED-COMMITMENT BLOCK-ID\n"
        "  cupidcoin-history recover-body PROFILE ARCHIVE OFFSET BLOCK-ID BODY-HASH NEW-FILE\n"
        "  cupidcoin-history repair-body PROFILE STOPPED-DIRECTORY BLOCK-ID BODY-HASH BODY-FILE\n"
        "  cupidcoin-history omit-bodies PROFILE ARCHIVE STOPPED-DIRECTORY EXPECTED-COMMITMENT BLOCKS:DIGEST BLOCK-ID [BLOCK-ID...]\n"
        "  cupidcoin-history prune-history PROFILE ARCHIVE STOPPED-DIRECTORY EXPECTED-COMMITMENT BLOCKS:DIGEST KEEP-RECENT\n"
        "  cupidcoin-history restore-branch PROFILE ARCHIVE STOPPED-DIRECTORY EXPECTED-COMMITMENT BLOCKS:DIGEST ANCESTOR-ID TARGET-ID\n"
        "  cupidcoin-history restore-branch-peer PROFILE STOPPED-DIRECTORY BLOCKS:DIGEST ANCESTOR-ID TARGET-ID [--limits REQUESTS BYTES MS] PEER [PEER...]\n"
        "  cupidcoin-history prune-branch-state PROFILE ARCHIVE STOPPED-DIRECTORY EXPECTED-COMMITMENT BLOCKS:DIGEST KEEP-RECENT INTERVAL\n"
        "  cupidcoin-history restore-omissions PROFILE ARCHIVE STOPPED-DIRECTORY EXPECTED-COMMITMENT [--reindex]\n"
        "  cupidcoin-history restore-peer PROFILE STOPPED-DIRECTORY [--reindex] [--limits REQUESTS BYTES MS] PEER [PEER...]\n"
        "Profiles: regtest, private-test, testnet-v1\n"
        "Keep the exported commitment independently. Verification without it does not\n"
        "establish completeness relative to a source. Locate verifies the full archive.\n"
        "Disk verification variants replay into a disposable store inside an owner-controlled parent.\n"
        "Export-disk requires an activated authenticated source with complete history.\n"
        "Restore-disk publishes a new v3 store after indexed replay and verified reopen.\n"
        "Recover-body checks one record against an independently retained ID and checksum.\n"
        "Repair-body checks those same values and validates the full history in schema v4 or later.\n"
        "Omit-bodies replaces selected bodies with checked markers in schema v5 or later.\n"
        "Prune-history omits bodies and undo below the retained height window in schema v6 or later.\n"
        "Restore-branch replays up to 256 accepted blocks from an intact ancestor tree.\n"
        "Restore-branch-peer replays that range using bodies fetched from explicit peers.\n"
        "Prune-branch-state retains recent trees and every INTERVALth ancestor on each branch.\n"
        "Keep the source archive and restart anchor outside the node directory.\n"
        "Restore-omissions fills checked body omissions in schema v5 or later from a bound archive.\n"
        "Restore-peer uses explicit numeric endpoints and shares its limits across all requests.\n"
        "With --reindex, either omission restore command rebuilds derived state in the same transaction.\n";
}
std::uint64_t parse_number(std::string_view value, const char* message) {
    std::uint64_t number = 0;
    const auto [end, error] = std::from_chars(value.data(), value.data() + value.size(), number);
    if (error != std::errc{} || end != value.data() + value.size())
        throw Error(message);
    return number;
}

struct PeerRecoveryArguments {
    SyncLimits limits;
    std::vector<PeerEndpoint> peers;
};

PeerRecoveryArguments parse_peer_arguments(int argc, char** argv, int index) {
    PeerRecoveryArguments arguments;
    if (index < argc && std::string_view(argv[index]) == "--limits") {
        if (argc - index < 5) throw Error("--limits requires a request count, byte count, and duration before peer endpoints");
        const auto requests = parse_number(argv[index + 1], "invalid peer recovery request count");
        const auto bytes = parse_number(argv[index + 2], "invalid peer recovery byte count");
        const auto millis = parse_number(argv[index + 3], "invalid peer recovery duration");
        if (requests > std::numeric_limits<std::size_t>::max() || bytes > std::numeric_limits<std::size_t>::max() ||
            millis > static_cast<std::uint64_t>(std::chrono::milliseconds::max().count()))
            throw Error("peer recovery allowance is outside the supported range");
        arguments.limits.max_blocks = static_cast<std::size_t>(requests);
        arguments.limits.max_bytes = static_cast<std::size_t>(bytes);
        arguments.limits.max_duration =
            std::chrono::milliseconds(static_cast<std::chrono::milliseconds::rep>(millis));
        index += 4;
    }
    for (; index < argc; ++index) arguments.peers.push_back(PeerEndpoint::parse(argv[index]));
    return arguments;
}
void print(const HistoryArchiveReport& report, bool source_bound) {
    std::cout << "{\"genesis\":\"" << hex(report.genesis)
              << "\",\"parameters\":\"" << hex(report.parameter_hash)
              << "\",\"tip\":\"" << hex(report.tip)
              << "\",\"work\":\"" << hex(report.work)
              << "\",\"commitment\":\"" << hex(report.commitment)
              << "\",\"block_records\":" << report.block_records
              << ",\"body_bytes\":" << report.body_bytes
              << ",\"largest_body_bytes\":" << report.largest_body_bytes
              << ",\"archive_bytes\":" << report.archive_bytes
              << ",\"source_bound\":" << (source_bound ? "true" : "false") << "}\n";
}

void print(const HistorySupplyAudit& report) {
    std::cout << "{\"genesis\":\"" << hex(report.history.genesis)
              << "\",\"tip\":\"" << hex(report.history.tip)
              << "\",\"commitment\":\"" << hex(report.history.commitment)
              << "\",\"selected_height\":" << report.selected_height
              << ",\"utxos\":" << report.utxos
              << ",\"scheduled_subsidy_atomic\":" << report.scheduled_subsidy
              << ",\"unclaimed_reward_atomic\":" << report.unclaimed_reward
              << ",\"utxo_value_atomic\":" << report.utxo_value << "}\n";
}
}

int main(int argc, char** argv) {
    using namespace cupid;
    try {
        if (argc == 2 && std::string_view(argv[1]) == "--help") {
            usage();
            return 0;
        }
        if (argc < 4) throw Error("wrong argument count; use --help");
        const std::string_view command(argv[1]);
        const auto profile = test_network_params(argv[2]);
        if (!profile) throw Error("unsupported test profile");
        require_crypto();
        if (command == "export" && argc == 5) {
            print(export_history_archive(argv[3], *profile, argv[4]), true);
        } else if (command == "export-disk" && argc == 6) {
            print(export_history_archive_disk(argv[3], *profile, argv[4], argv[5]), true);
        } else if (command == "verify" && (argc == 4 || argc == 5)) {
            const auto expected = argc == 5 ? std::optional<Hash>(hash_from_hex(argv[4])) : std::nullopt;
            print(verify_history_archive(argv[3], *profile, expected), expected.has_value());
        } else if (command == "audit-supply" && argc == 5) {
            print(audit_history_supply(argv[3], *profile, hash_from_hex(argv[4])));
        } else if (command == "audit-supply-disk" && argc == 6) {
            print(audit_history_supply(argv[3], *profile, hash_from_hex(argv[5]), argv[4]));
        } else if (command == "verify-disk" && (argc == 5 || argc == 6)) {
            const auto expected = argc == 6 ? std::optional<Hash>(hash_from_hex(argv[5])) : std::nullopt;
            print(verify_history_archive_disk(argv[3], *profile, argv[4], expected), expected.has_value());
        } else if (command == "restore" && argc == 6) {
            print(restore_history_archive(argv[3], argv[4], *profile, hash_from_hex(argv[5])), true);
        } else if (command == "restore-disk" && argc == 6) {
            print(restore_history_archive_disk(argv[3], argv[4], *profile, hash_from_hex(argv[5])), true);
        } else if ((command == "locate" && argc == 6) || (command == "locate-disk" && argc == 7)) {
            const bool disk = command == "locate-disk";
            const auto expected = hash_from_hex(argv[disk ? 5 : 4]);
            const auto id = hash_from_hex(argv[disk ? 6 : 5]);
            std::optional<HistoryArchiveLocation> found;
            const auto visit = [&](const HistoryArchiveLocation& location) {
                if (location.id == id) found = location;
            };
            const auto report = disk ? verify_history_archive_locations_disk(argv[3], *profile, argv[4], expected, visit)
                                     : verify_history_archive_locations(argv[3], *profile, expected, visit);
            if (!found) throw Error("block has no record in verified archive");
            std::cout << "{\"offset\":" << found->offset << ",\"id\":\"" << hex(found->id)
                      << "\",\"body_hash\":\"" << hex(found->body_hash)
                      << "\",\"commitment\":\"" << hex(report.commitment) << "\"}\n";
        } else if (command == "recover-body" && argc == 8) {
            const auto id = hash_from_hex(argv[5]);
            const auto hash = hash_from_hex(argv[6]);
            const auto length = recover_history_archive_body(argv[3], *profile,
                parse_number(argv[4], "invalid archive record offset"),
                id, hash, argv[7]);
            std::cout << "{\"id\":\"" << hex(id) << "\",\"body_hash\":\"" << hex(hash)
                      << "\",\"body_bytes\":" << length << "}\n";
        } else if (command == "repair-body" && argc == 7) {
            const auto id = hash_from_hex(argv[4]);
            const auto hash = hash_from_hex(argv[5]);
            const auto body = read_file(argv[6], MAX_BLOCK_BYTES);
            Chainstate::repair_block_body(argv[3], *profile, id, hash, body);
            std::cout << "{\"id\":\"" << hex(id) << "\",\"body_hash\":\"" << hex(hash)
                      << "\",\"body_bytes\":" << body.size() << "}\n";
        } else if (command == "omit-bodies" && argc >= 8) {
            const auto expected = hash_from_hex(argv[5]);
            const auto anchor = parse_restart_anchor(argv[6]);
            std::vector<Hash> blocks;
            blocks.reserve(static_cast<std::size_t>(argc - 7));
            for (int index = 7; index < argc; ++index) blocks.push_back(hash_from_hex(argv[index]));
            const auto omitted = omit_history_archive_bodies(argv[3], argv[4], *profile, expected, anchor, blocks);
            std::cout << "{\"omitted_bodies\":" << omitted << ",\"archive_commitment\":\""
                      << hex(expected) << "\"}\n";
        } else if (command == "prune-history" && argc == 8) {
            const auto expected = hash_from_hex(argv[5]);
            const auto anchor = parse_restart_anchor(argv[6]);
            const auto keep = parse_number(argv[7], "invalid recent block count");
            const auto report = prune_history_archive(argv[3], argv[4], *profile, expected, anchor, keep);
            std::cout << "{\"through_height\":" << report.through_height
                      << ",\"omitted_bodies\":" << report.omitted_bodies
                      << ",\"omitted_undo\":" << report.omitted_undo
                      << ",\"archive_commitment\":\"" << hex(expected) << "\"}\n";
        } else if (command == "restore-branch" && argc == 9) {
            const auto expected = hash_from_hex(argv[5]);
            const auto anchor = parse_restart_anchor(argv[6]);
            const auto ancestor = hash_from_hex(argv[7]);
            const auto target = hash_from_hex(argv[8]);
            const auto report = restore_history_branch_nodes(argv[3], argv[4], *profile, expected, anchor,
                ancestor, target);
            std::cout << "{\"replayed_blocks\":" << report.replayed_blocks << ",\"body_bytes\":" << report.body_bytes
                      << ",\"restored_nodes\":" << report.restored_nodes;
            if (report.restored_roots) std::cout << ",\"restored_roots\":" << report.restored_roots;
            if (report.restored_undos) std::cout << ",\"restored_undos\":" << report.restored_undos
                                               << ",\"restored_undo_bytes\":" << report.restored_undo_bytes;
            std::cout << ",\"archive_commitment\":\""
                      << hex(expected) << "\"}\n";
        } else if (command == "restore-branch-peer" && argc >= 8) {
            const auto anchor = parse_restart_anchor(argv[4]);
            const auto ancestor = hash_from_hex(argv[5]);
            const auto target = hash_from_hex(argv[6]);
            const auto arguments = parse_peer_arguments(argc, argv, 7);
            const auto report = restore_branch_from_peers(argv[3], *profile, anchor, ancestor, target,
                arguments.peers, arguments.limits);
            std::cout << "{\"replayed_blocks\":" << report.branch.replayed_blocks
                      << ",\"body_bytes\":" << report.branch.body_bytes
                      << ",\"restored_nodes\":" << report.branch.restored_nodes;
            if (report.branch.restored_roots) std::cout << ",\"restored_roots\":" << report.branch.restored_roots;
            if (report.branch.restored_undos) std::cout << ",\"restored_undos\":" << report.branch.restored_undos
                                                      << ",\"restored_undo_bytes\":" << report.branch.restored_undo_bytes;
            std::cout << ",\"charged_bytes\":" << report.charged_bytes << "}\n";
        } else if (command == "prune-branch-state" && argc == 9) {
            const auto expected = hash_from_hex(argv[5]);
            const auto anchor = parse_restart_anchor(argv[6]);
            const auto keep = parse_number(argv[7], "invalid recent block count");
            const auto interval = parse_number(argv[8], "invalid branch retention interval");
            const auto report = prune_history_branch_state(argv[3], argv[4], *profile, expected, anchor, keep, interval);
            std::cout << "{\"through_height\":" << report.through_height << ",\"omitted_roots\":" << report.omitted_roots
                      << ",\"nodes_retained\":" << report.nodes_retained << ",\"nodes_removed\":" << report.nodes_removed
                      << ",\"archive_commitment\":\"" << hex(expected) << "\"}\n";
        } else if (command == "restore-omissions" &&
                   (argc == 6 || (argc == 7 && std::string_view(argv[6]) == "--reindex"))) {
            const auto expected = hash_from_hex(argv[5]);
            const bool reindex = argc == 7;
            const auto mode = reindex ? HistoryRecoveryMode::reindex : HistoryRecoveryMode::verify;
            const auto restored = restore_history_archive_omissions(argv[3], argv[4], *profile, expected, mode);
            std::cout << "{\"restored_bodies\":" << restored << ",\"archive_commitment\":\""
                      << hex(expected) << '"';
            if (reindex) std::cout << ",\"reindexed\":true";
            std::cout << "}\n";
        } else if (command == "restore-peer") {
            const bool reindex = argc > 4 && std::string_view(argv[4]) == "--reindex";
            const auto mode = reindex ? HistoryRecoveryMode::reindex : HistoryRecoveryMode::verify;
            const auto arguments = parse_peer_arguments(argc, argv, reindex ? 5 : 4);
            const auto report = restore_omissions_from_peers(argv[3], *profile, arguments.peers,
                arguments.limits, mode);
            std::cout << "{\"restored_bodies\":" << report.restored_bodies
                      << ",\"charged_bytes\":" << report.charged_bytes;
            if (reindex) std::cout << ",\"reindexed\":true";
            std::cout << "}\n";
        } else throw Error("unknown operation or wrong argument count; use --help");
        return 0;
    } catch (const std::exception& error) {
        std::cerr << "cupidcoin-history: " << error.what() << '\n';
        return 1;
    }
}
