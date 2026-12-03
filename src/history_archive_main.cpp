// Copyright (c) 2026 The CupidCoin developers. Distributed under the MIT license.
#include "cupid/history_archive.hpp"
#include "cupid/crypto.hpp"
#include <iostream>

namespace {
using namespace cupid;
void usage() {
    std::cout <<
        "Usage (offline, explicit test profile):\n"
        "  cupidcoin-history export PROFILE SOURCE-DIRECTORY ARCHIVE\n"
        "  cupidcoin-history verify PROFILE ARCHIVE [EXPECTED-COMMITMENT]\n"
        "  cupidcoin-history restore PROFILE ARCHIVE NEW-DIRECTORY EXPECTED-COMMITMENT\n"
        "Profiles: regtest, private-test, testnet-v1\n"
        "Keep the exported commitment independently. Verification without it does not\n"
        "establish completeness relative to a source. No operation prunes history.\n";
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
        } else if (command == "restore" && argc == 6) {
            print(restore_history_archive(argv[3], argv[4], *profile, hash_from_hex(argv[5])), true);
        } else throw Error("unknown operation or wrong argument count; use --help");
        return 0;
    } catch (const std::exception& error) {
        std::cerr << "cupidcoin-history: " << error.what() << '\n';
        return 1;
    }
}
