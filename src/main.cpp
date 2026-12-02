// Copyright (c) 2026 The CupidCoin developers. Distributed under the MIT license.
#include "cupid/network.hpp"
#include <charconv>
#include <cstdlib>
#include <filesystem>
#include <iomanip>
#include <iostream>
#include <limits>
#include <sstream>
#include <string_view>

namespace {
using namespace cupid;

std::uint64_t integer(std::string_view value) {
    std::uint64_t result = 0;
    const auto parsed = std::from_chars(value.data(), value.data()+value.size(), result);
    if (value.empty() || parsed.ec != std::errc{} || parsed.ptr != value.data()+value.size())
        throw Error("expected an unsigned decimal integer");
    return result;
}

Amount parse_amount(std::string_view value) {
    const auto dot = value.find('.');
    const auto whole_text = value.substr(0, dot);
    const auto whole = integer(whole_text);
    if (whole > MAX_MONEY / COIN) throw Error("amount exceeds money range");
    Amount fraction = 0;
    if (dot != std::string_view::npos) {
        const auto digits = value.substr(dot+1);
        if (digits.empty() || digits.size() > 8) throw Error("amount needs one to eight fractional digits");
        fraction = integer(digits);
        for (std::size_t i = digits.size(); i < 8; ++i) fraction *= 10;
    }
    const auto result = whole*COIN + fraction;
    if (result > MAX_MONEY) throw Error("amount exceeds money range");
    return result;
}

std::string format_amount(Amount amount) {
    std::ostringstream out;
    out << amount / COIN << '.' << std::setw(8) << std::setfill('0') << amount % COIN;
    return out.str();
}

std::filesystem::path default_directory() {
    if (const char* xdg = std::getenv("XDG_DATA_HOME"); xdg && *xdg)
        return std::filesystem::path(xdg) / "cupidcoin" / "regtest";
    if (const char* home = std::getenv("HOME"); home && *home)
        return std::filesystem::path(home) / ".local" / "share" / "cupidcoin" / "regtest";
    throw Error("set --datadir when HOME and XDG_DATA_HOME are unavailable");
}

void usage() {
    std::cout <<
        "CupidCoin Core 0.1.0 (experimental local regtest)\n"
        "Usage: cupidcoin [--datadir DIRECTORY] COMMAND [ARGS]\n\n"
        "init                              Create a restricted plaintext test wallet\n"
        "address                           Print this wallet's regtest address\n"
        "info                              Show the fully validated chain state\n"
        "balance [ADDRESS]                 Show confirmed and next-block mature funds\n"
        "mine COUNT [ADDRESS]              Mine local blocks (1..10000)\n"
        "send ADDRESS AMOUNT FEE           Sign and queue a payment; decimal coin units\n"
        "create-payment ADDRESS AMOUNT FEE FILE  Sign a transaction into a new file\n"
        "submit FILE                       Validate and queue a transaction file\n"
        "export-block HASH FILE            Export an accepted block to a new file\n"
        "import-block FILE                 Validate and store a block\n"
        "serve PORT                        Serve blocks/transactions on 127.0.0.1\n"
        "sync PORT                         Fetch and validate blocks from localhost\n"
        "relay PORT FILE                   Send a transaction to a localhost node\n"
        "verify                            Replay and validate the complete block log\n"
        "--version                         Print the core and crypto versions\n\n"
        "One coin = 100000000 units. Regtest rewards mature after 100 blocks.\n"
        "Only regtest is implemented. Use a Linux filesystem for wallet permissions.\n";
}

std::uint16_t port_number(std::string_view value) {
    const auto port = integer(value);
    if (port == 0 || port > 65535) throw Error("port must be in 1..65535");
    return static_cast<std::uint16_t>(port);
}

void print_info(const Node& node) {
    std::cout << "{\"network\":\"regtest\",\"height\":" << node.chain().tip_header().height
              << ",\"tip\":\"" << hex(node.chain().tip())
              << "\",\"chainwork\":\"" << hex(node.chain().work())
              << "\",\"utxos\":" << node.chain().ledger().coins.size()
              << ",\"stored_blocks\":" << node.chain().arrival_order().size()
              << ",\"mempool\":" << node.pending().size()
              << ",\"recovered_tail\":" << (node.recovered_tail() ? "true" : "false") << "}\n";
}
}

int main(int argc, char** argv) {
    try {
        using namespace cupid;
        int index = 1;
        std::filesystem::path directory;
        if (index < argc && std::string_view(argv[index]) == "--datadir") {
            if (++index >= argc) throw Error("--datadir needs a directory");
            directory = argv[index++];
            if (directory.empty()) throw Error("--datadir cannot be empty");
        }
        if (index == argc || std::string_view(argv[index]) == "--help") {
            usage(); return 0;
        }
        const std::string command = argv[index++];
        if (command == "--version") {
            std::cout << "CupidCoin Core 0.1.0\n" << crypto_version() << '\n'; return 0;
        }
        require_crypto();
        auto need = [&](int minimum, int maximum) {
            if (argc-index < minimum || argc-index > maximum)
                throw Error("wrong argument count; use --help");
        };
        if (command == "relay") {
            need(2,2);
            const auto tx = decode_transaction(read_file(argv[index+1], MAX_TX_BYTES));
            std::cout << hex(relay_transaction(tx, port_number(argv[index]))) << '\n';
            return 0;
        }
        if (directory.empty()) directory = default_directory();
        Node node(directory);
        const auto wallet_path = directory / "wallet.pem";
        if (command == "init") {
            need(0,0);
            if (!std::filesystem::exists(wallet_path)) KeyPair::generate().save(wallet_path);
            std::cout << address(KeyPair::load(wallet_path).owner()) << '\n';
        } else if (command == "address") {
            need(0,0);
            std::cout << address(KeyPair::load(wallet_path).owner()) << '\n';
        } else if (command == "info" || command == "verify") {
            need(0,0); print_info(node);
        } else if (command == "balance") {
            need(0,1);
            const auto owner = index == argc ? KeyPair::load(wallet_path).owner() : parse_address(argv[index]);
            std::cout << "{\"confirmed\":\"" << format_amount(node.balance(owner))
                      << "\",\"mature_next_block\":\"" << format_amount(node.balance(owner,true)) << "\"}\n";
        } else if (command == "mine") {
            need(1,2);
            const auto count = integer(argv[index]);
            if (count == 0 || count > 10'000) throw Error("mine count must be in 1..10000");
            const auto owner = argc-index == 2 ? parse_address(argv[index+1]) : KeyPair::load(wallet_path).owner();
            for (std::uint64_t i=0; i<count; ++i) node.mine(owner);
            print_info(node);
        } else if (command == "send" || command == "create-payment") {
            const bool file = command == "create-payment";
            need(file ? 4 : 3, file ? 4 : 3);
            const auto tx = node.payment(KeyPair::load(wallet_path), parse_address(argv[index]),
                                         parse_amount(argv[index+1]), parse_amount(argv[index+2]));
            if (file) write_file_new(argv[index+3], encode_transaction(tx));
            else node.submit(tx);
            std::cout << hex(transaction_id(tx)) << '\n';
        } else if (command == "submit") {
            need(1,1);
            std::cout << hex(node.submit(decode_transaction(read_file(argv[index],MAX_TX_BYTES)))) << '\n';
        } else if (command == "export-block") {
            need(2,2);
            const auto id = hash_from_hex(argv[index]);
            if (!node.chain().contains(id)) throw Error("unknown block hash");
            write_file_new(argv[index+1], encode_block(node.chain().block(id)));
        } else if (command == "import-block") {
            need(1,1);
            node.accept_block(decode_block(read_file(argv[index],MAX_BLOCK_BYTES)));
            print_info(node);
        } else if (command == "serve") {
            need(1,1);
            const auto port = port_number(argv[index]);
            std::cout << "Serving local regtest peers on 127.0.0.1:" << port << std::endl;
            serve(node,port);
        } else if (command == "sync") {
            need(1,1);
            const auto imported = sync_peer(node,port_number(argv[index]));
            std::cout << "{\"new_blocks\":" << imported << ",\"height\":"
                      << node.chain().tip_header().height << "}\n";
        } else {
            throw Error("unknown command or network option; use --help");
        }
        return 0;
    } catch (const std::exception& e) {
        std::cerr << "cupidcoin: " << e.what() << '\n';
        return 1;
    }
}
