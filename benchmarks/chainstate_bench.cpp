// Copyright (c) 2026 The CupidCoin developers. Distributed under the MIT license.
#include "cupid/node.hpp"
#include <sqlite3.h>
#include <array>
#include <charconv>
#include <chrono>
#include <filesystem>
#include <iomanip>
#include <iostream>
#include <string_view>
#include <unistd.h>

namespace {
using namespace cupid;
using Clock = std::chrono::steady_clock;

class TemporaryDirectory {
public:
    TemporaryDirectory() {
        char name[] = "/tmp/cupid-chainstate-bench-XXXXXX";
        const auto created = ::mkdtemp(name);
        if (!created) throw Error("cannot create benchmark directory");
        path = created;
    }
    ~TemporaryDirectory() {
        std::error_code ignored;
        std::filesystem::remove_all(path, ignored);
    }
    TemporaryDirectory(const TemporaryDirectory&) = delete;
    TemporaryDirectory& operator=(const TemporaryDirectory&) = delete;
    std::filesystem::path path;
};

double milliseconds(Clock::time_point start) {
    return std::chrono::duration<double, std::milli>(Clock::now() - start).count();
}

void require(bool condition, const char* reason) {
    if (!condition) throw Error(reason);
}
} // namespace

/** Measure synthetic regtest persistence, cached restart and full revalidation. */
int main(int argc, char** argv) {
    try {
        using namespace cupid;
        std::uint64_t blocks = 1000;
        if (argc > 2) throw Error("usage: chainstate_bench [blocks: 100..10000]");
        if (argc == 2) {
            const std::string_view input(argv[1]);
            const auto parsed = std::from_chars(input.data(), input.data() + input.size(), blocks);
            if (parsed.ec != std::errc{} || parsed.ptr != input.data() + input.size())
                throw Error("block count must be an unsigned integer");
        }
        if (blocks < 100 || blocks > 10000) throw Error("block count must be in 100..10000");
        require_crypto();
        TemporaryDirectory directory;
        const auto key = KeyPair::generate();
        ConsensusParams params;
        params.coinbase_maturity = 2;
        const auto start_time = params.genesis_timestamp + 100'000;
        Hash tip{};
        Work work{};
        Ledger ledger;
        std::size_t payments = 0;
        std::size_t confirmed_payments = 0;
        std::size_t input_signatures = 0;
        std::size_t encoded_bytes = 0;
        const auto ingest_start = Clock::now();
        {
            Node node(directory.path, params);
            for (std::uint64_t height = 1; height <= blocks; ++height) {
                if (height > 100 && height % 4 == 0) {
                    node.submit(node.payment(key, key.owner(), COIN, 1000));
                    ++payments;
                }
                const auto block = node.mine(key.owner(), start_time + height);
                encoded_bytes += encode_block(block).size();
                for (const auto& transaction : block.transactions) {
                    if (!transaction.coinbase) {
                        ++confirmed_payments;
                        input_signatures += transaction.inputs.size();
                    }
                }
            }
            require(confirmed_payments == payments, "submitted payments were not all confirmed");
            tip = node.chain().tip();
            work = node.chain().work();
            ledger = node.chain().ledger();
        }
        const auto ingest_ms = milliseconds(ingest_start);
        std::array<double, 3> open_ms{};
        std::optional<StartupStorageReport> startup;
        double verify_ms = 0;
        for (std::size_t i = 0; i < open_ms.size(); ++i) {
            const auto begin = Clock::now();
            Node node(directory.path, params);
            open_ms[i] = milliseconds(begin);
            require(node.loaded_chainstate() && node.replayed_blocks() == 0,
                    "cached startup unexpectedly replayed history");
            require(node.chain().tip() == tip && node.chain().work() == work &&
                    node.chain().ledger() == ledger, "cached startup changed accepted state");
            const auto report = node.startup_storage_report();
            require(report && report->tip == tip && report->block_records == blocks &&
                    report->body_bytes == encoded_bytes &&
                    report->selected_coins == ledger.coins.size() &&
                    report->selected_transaction_ids == ledger.transaction_ids.size(),
                    "cached startup report disagrees with fixture");
            if (startup) require(startup == report, "cached startup report changed");
            startup = report;
            if (i == 0) {
                const auto verify_start = Clock::now();
                node.verify();
                verify_ms = milliseconds(verify_start);
            }
        }
        const auto reindex_start = Clock::now();
        {
            Node rebuilt(directory.path, params, ChainstateMode::reindex);
            require(!rebuilt.loaded_chainstate() && rebuilt.replayed_blocks() == blocks,
                    "reindex did not fully replay stored blocks");
            require(rebuilt.chain().tip() == tip && rebuilt.chain().work() == work &&
                    rebuilt.chain().ledger() == ledger, "reindex changed accepted state");
        }
        const auto reindex_ms = milliseconds(reindex_start);
        const auto database_bytes = std::filesystem::file_size(directory.path / "chainstate.sqlite");
        std::cout << std::fixed << std::setprecision(3)
                  << "{\n  \"profile\": \"synthetic regtest, maturity 2, one self-payment every fourth block after 100\",\n"
                  << "  \"compiler\": " << std::quoted(__VERSION__) << ",\n"
                  << "  \"openssl\": " << std::quoted(crypto_version()) << ",\n"
                  << "  \"sqlite\": " << std::quoted(sqlite3_libversion()) << ",\n"
                  << "  \"blocks\": " << blocks << ",\n"
                  << "  \"signed_payments\": " << payments << ",\n"
                  << "  \"confirmed_payments\": " << confirmed_payments << ",\n"
                  << "  \"input_signatures\": " << input_signatures << ",\n"
                  << "  \"encoded_block_bytes\": " << encoded_bytes << ",\n"
                  << "  \"database_bytes\": " << database_bytes << ",\n"
                  << "  \"utxos\": " << ledger.coins.size() << ",\n"
                  << "  \"cached_scan\": {\n"
                  << "    \"block_records\": " << startup->block_records << ",\n"
                  << "    \"body_bytes\": " << startup->body_bytes << ",\n"
                  << "    \"undo_bytes\": " << startup->undo_bytes << ",\n"
                  << "    \"largest_record_payload_bytes\": " << startup->largest_record_payload_bytes << ",\n"
                  << "    \"selected_coins\": " << startup->selected_coins << ",\n"
                  << "    \"selected_transaction_ids\": " << startup->selected_transaction_ids << "\n  },\n"
                  << "  \"initial_ingest_ms\": " << ingest_ms << ",\n"
                  << "  \"cached_open_ms\": [" << open_ms[0] << ", " << open_ms[1] << ", " << open_ms[2] << "],\n"
                  << "  \"full_verify_ms\": " << verify_ms << ",\n"
                  << "  \"reindex_ms\": " << reindex_ms << "\n}\n";
        return 0;
    } catch (const std::exception& error) {
        std::cerr << "chainstate_bench: " << error.what() << '\n';
        return 1;
    }
}
