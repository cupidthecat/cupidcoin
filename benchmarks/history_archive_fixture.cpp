// Copyright (c) 2026 The CupidCoin developers. Distributed under the MIT license.
#include "cupid/node.hpp"
#include "cupid/crypto.hpp"
#include <charconv>
#include <iostream>
#include <sys/stat.h>

/** Prepare a new disposable standard-regtest history. The private key exists
 * only during this process; the fixture never writes a wallet or connects.
 */
int main(int argc, char** argv) {
    using namespace cupid;
    try {
        if (argc != 3) throw Error("usage: history_archive_fixture NEW-DIRECTORY BLOCKS");
        const std::string_view count(argv[2]);
        std::uint64_t blocks = 0;
        const auto parsed = std::from_chars(count.data(), count.data() + count.size(), blocks);
        if (parsed.ec != std::errc{} || parsed.ptr != count.data() + count.size() ||
            blocks < 100 || blocks > 10000)
            throw Error("benchmark block count must be 100..10000");
        require_crypto();
        const auto key = KeyPair::generate();
        const ConsensusParams params;
        const std::filesystem::path path(argv[1]);
        if (::mkdir(path.c_str(), 0700) != 0)
            throw Error("fixture requires a new directory");
        std::uint64_t payments = 0, confirmed = 0, signatures = 0;
        std::uint64_t body_bytes = 0;
        Hash tip{};
        {
            Node node(path, params);
            for (std::uint64_t height = 1; height <= blocks; ++height) {
                if (height > params.coinbase_maturity + 1 && height % 4 == 0) {
                    node.submit(node.payment(key, key.owner(), COIN, 1000));
                    ++payments;
                }
                const auto block = node.mine(key.owner(), params.genesis_timestamp + 100'000 + height);
                body_bytes += encode_block(block).size();
                for (const auto& tx : block.transactions) {
                    if (!tx.coinbase) {
                        ++confirmed;
                        signatures += tx.inputs.size();
                    }
                }
            }
            if (confirmed != payments || node.chain().arrival_order().size() != blocks)
                throw Error("fixture did not confirm expected transactions");
            tip = node.chain().tip();
        }
        std::cout << "{\"blocks\":" << blocks << ",\"payments\":" << payments
                  << ",\"signatures\":" << signatures << ",\"body_bytes\":" << body_bytes
                  << ",\"tip\":\"" << hex(tip) << "\"}\n";
        return 0;
    } catch (const std::exception& error) {
        std::cerr << "history_archive_fixture: " << error.what() << '\n';
        return 1;
    }
}
