// Copyright (c) 2026 The CupidCoin developers. Distributed under the MIT license.
#include "cupid/history_archive.hpp"
#include "cupid/chainstate.hpp"
#include "cupid/crypto.hpp"
#include <charconv>
#include <iostream>

namespace {
using namespace cupid;
void usage() {
    std::cout <<
        "Usage (offline, explicit test profile):\n"
        "  cupidcoin-history export PROFILE SOURCE-DIRECTORY ARCHIVE\n"
        "  cupidcoin-history verify PROFILE ARCHIVE [EXPECTED-COMMITMENT]\n"
        "  cupidcoin-history verify-disk PROFILE ARCHIVE SCRATCH-PARENT [EXPECTED-COMMITMENT]\n"
        "  cupidcoin-history restore PROFILE ARCHIVE NEW-DIRECTORY EXPECTED-COMMITMENT\n"
        "  cupidcoin-history locate PROFILE ARCHIVE EXPECTED-COMMITMENT BLOCK-ID\n"
        "  cupidcoin-history locate-disk PROFILE ARCHIVE SCRATCH-PARENT EXPECTED-COMMITMENT BLOCK-ID\n"
        "  cupidcoin-history recover-body PROFILE ARCHIVE OFFSET BLOCK-ID BODY-HASH NEW-FILE\n"
        "  cupidcoin-history repair-body PROFILE STOPPED-DIRECTORY BLOCK-ID BODY-HASH BODY-FILE\n"
        "  cupidcoin-history restore-omissions PROFILE ARCHIVE STOPPED-DIRECTORY EXPECTED-COMMITMENT\n"
        "Profiles: regtest, private-test, testnet-v1\n"
        "Keep the exported commitment independently. Verification without it does not\n"
        "establish completeness relative to a source. Locate verifies the full archive.\n"
        "Disk variants replay into a disposable store inside an owner-controlled parent.\n"
        "Recover-body checks one record against an independently retained ID and checksum.\n"
        "Repair-body checks those same values and validates the full v4 or v5 history.\n"
        "Restore-omissions fills omissions in a v5 store from a bound archive.\n"
        "No operation prunes history.\n";
}
std::uint64_t parse_offset(std::string_view value) {
    std::uint64_t offset = 0;
    const auto [end, error] = std::from_chars(value.data(), value.data() + value.size(), offset);
    if (error != std::errc{} || end != value.data() + value.size())
        throw Error("invalid archive record offset");
    return offset;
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
        } else if (command == "verify" && (argc == 4 || argc == 5)) {
            const auto expected = argc == 5 ? std::optional<Hash>(hash_from_hex(argv[4])) : std::nullopt;
            print(verify_history_archive(argv[3], *profile, expected), expected.has_value());
        } else if (command == "verify-disk" && (argc == 5 || argc == 6)) {
            const auto expected = argc == 6 ? std::optional<Hash>(hash_from_hex(argv[5])) : std::nullopt;
            print(verify_history_archive_disk(argv[3], *profile, argv[4], expected), expected.has_value());
        } else if (command == "restore" && argc == 6) {
            print(restore_history_archive(argv[3], argv[4], *profile, hash_from_hex(argv[5])), true);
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
            const auto length = recover_history_archive_body(argv[3], *profile, parse_offset(argv[4]),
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
        } else if (command == "restore-omissions" && argc == 6) {
            const auto expected = hash_from_hex(argv[5]);
            const auto restored = restore_history_archive_omissions(argv[3], argv[4], *profile, expected);
            std::cout << "{\"restored_bodies\":" << restored << ",\"archive_commitment\":\""
                      << hex(expected) << "\"}\n";
        } else throw Error("unknown operation or wrong argument count; use --help");
        return 0;
    } catch (const std::exception& error) {
        std::cerr << "cupidcoin-history: " << error.what() << '\n';
        return 1;
    }
}
