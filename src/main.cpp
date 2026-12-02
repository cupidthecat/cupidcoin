// Copyright (c) 2026 The CupidCoin developers. Distributed under the MIT license.
#include "cupid/network.hpp"
#include "wallet_file.hpp"
#include <openssl/crypto.h>
#include <openssl/ui.h>
#include <sqlite3.h>
#include <cerrno>
#include <charconv>
#include <cstdlib>
#include <cstring>
#include <filesystem>
#include <iomanip>
#include <iostream>
#include <limits>
#include <sstream>
#include <string_view>
#include <fcntl.h>
#include <unistd.h>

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

struct Passphrase {
    std::array<Byte, MAX_WALLET_PASSPHRASE_BYTES + 1> bytes{};
    std::size_t size = 0;
    Passphrase() = default;
    ~Passphrase() { OPENSSL_cleanse(bytes.data(), bytes.size()); }
    Passphrase(const Passphrase&) = delete;
    Passphrase& operator=(const Passphrase&) = delete;
    std::span<const Byte> value() const { return {bytes.data(), size}; }
};

void read_passphrase_line(int fd, Passphrase& passphrase) {
    // Read one line without buffering additional secrets or placing them in argv.
    while (passphrase.size < passphrase.bytes.size()) {
        auto& next = passphrase.bytes[passphrase.size];
        const auto count = ::read(fd, &next, 1);
        if (count < 0 && errno == EINTR) continue;
        if (count != 1) throw Error("Passphrase input must contain a complete newline-terminated line");
        if (next == '\n') {
            next = 0;
            return;
        }
        if (next == 0) throw Error("Passphrase input cannot contain NUL bytes");
        ++passphrase.size;
    }
    throw Error("Wallet passphrase exceeds 1024 bytes");
}

void read_passphrase(int fd, Passphrase& passphrase, bool confirm) {
    Passphrase verification;
    if (fd >= 0) {
        if (::isatty(fd)) throw Error("--passphrase-fd must refer to a non-terminal input");
        read_passphrase_line(fd, passphrase);
        if (confirm) {
            read_passphrase_line(fd, verification);
            if (verification.size != passphrase.size ||
                CRYPTO_memcmp(verification.bytes.data(), passphrase.bytes.data(), passphrase.size) != 0)
                throw Error("Wallet passphrases do not match");
        }
    } else {
        const auto terminal = ::open("/dev/tty", O_RDWR | O_CLOEXEC);
        if (terminal < 0) throw Error("No controlling terminal; use --passphrase-fd with a private input pipe");
        const bool tty = ::isatty(terminal) != 0;
        ::close(terminal);
        if (!tty) throw Error("Cannot read a passphrase from a terminal");
        if (UI_UTIL_read_pw(reinterpret_cast<char*>(passphrase.bytes.data()),
                            reinterpret_cast<char*>(verification.bytes.data()),
                            static_cast<int>(passphrase.bytes.size()),
                            confirm ? "New wallet passphrase: " : "Wallet passphrase: ",
                            confirm ? 1 : 0) != 0)
            throw Error("Cannot read or confirm wallet passphrase");
        passphrase.size = std::strlen(reinterpret_cast<const char*>(passphrase.bytes.data()));
    }
    if (passphrase.size == 0) throw Error("Wallet passphrase cannot be empty");
    if (confirm && passphrase.size < MIN_NEW_WALLET_PASSPHRASE_BYTES)
        throw Error("New wallet passphrase must contain at least 12 bytes");
}

bool wallet_exists(const std::filesystem::path& file) {
    // A dangling symbolic link is an occupied filename too.
    return std::filesystem::exists(std::filesystem::symlink_status(file));
}

void usage() {
    std::cout <<
        "CupidCoin Core 0.1.0 (experimental regtest)\n"
        "Usage: cupidcoin [--datadir DIRECTORY] [--passphrase-fd FD | --plaintext-regtest] COMMAND [ARGS]\n\n"
        "init                              Create or unlock an encrypted single-key wallet\n"
        "wallet-migrate                    Encrypt an existing wallet.pem without deleting it\n"
        "wallet-backup FILE                Write a new encrypted backup with the same passphrase\n"
        "wallet-restore FILE               Restore an encrypted backup into an empty wallet directory\n"
        "address                           Print this wallet's regtest address\n"
        "info                              Show the persisted accepted chain state\n"
        "balance [ADDRESS]                 Show confirmed and next-block mature funds\n"
        "mine COUNT [ADDRESS]              Mine local blocks (1..10000)\n"
        "send ADDRESS AMOUNT FEE           Sign and queue a payment; decimal coin units\n"
        "create-payment ADDRESS AMOUNT FEE FILE  Sign a transaction into a new file\n"
        "submit FILE                       Validate and queue a transaction file\n"
        "export-block HASH FILE            Export an accepted block to a new file\n"
        "import-block FILE                 Validate and store a block\n"
        "serve ENDPOINT                    Serve blocks and transactions at a numeric address\n"
        "sync ENDPOINT [--max-blocks N] [--max-bytes N] [--max-time-ms N]\n"
        "                                  Fetch a bounded batch from a peer; repeat to resume\n"
        "relay ENDPOINT FILE               Send a transaction to a numeric peer\n"
        "verify                            Fully validate stored blocks and compare chainstate\n"
        "reindex                           Rebuild chainstate by validating stored blocks\n"
        "--version                         Print the core and dependency versions\n\n"
        "ENDPOINT is PORT (127.0.0.1), IPv4:PORT, or [IPv6]:PORT. Ports are 1..65535.\n"
        "IPv6 listeners accept IPv6 only. Wildcard addresses are for listening only.\n"
        "Hostnames and scoped/link-local IPv6 addresses are unsupported.\n"
        "One coin = 100000000 units. Regtest rewards mature after 100 blocks.\n"
        "Only regtest is implemented. Use a Linux filesystem for wallet permissions.\n"
        "Wallet passphrases are read without terminal echo. --passphrase-fd reads a private\n"
        "non-terminal descriptor: one newline-terminated passphrase, twice for new wallets.\n"
        "--plaintext-regtest permits insecure legacy wallet fixtures only.\n";
}

std::uint16_t port_number(std::string_view value) {
    const auto port = integer(value);
    if (port == 0 || port > 65535) throw Error("port must be in 1..65535");
    return static_cast<std::uint16_t>(port);
}

PeerEndpoint endpoint_argument(std::string_view value) {
    if (value.find_first_of("[:") == std::string_view::npos)
        return PeerEndpoint::loopback(port_number(value));
    return PeerEndpoint::parse(value);
}

SyncLimits sync_limits(int argc, char** argv, int index) {
    SyncLimits limits;
    unsigned seen = 0;
    while (index < argc) {
        const std::string_view option(argv[index++]);
        unsigned flag = 0;
        if (option == "--max-blocks") flag = 1;
        else if (option == "--max-bytes") flag = 2;
        else if (option == "--max-time-ms") flag = 4;
        else throw Error("unknown sync option");
        if (index == argc || (seen & flag) != 0) throw Error("sync option needs one value and cannot repeat");
        seen |= flag;
        const auto value = integer(argv[index++]);
        if (flag == 4) {
            if (value > static_cast<std::uint64_t>(std::chrono::milliseconds::max().count()))
                throw Error("sync duration is outside the supported range");
            limits.max_duration = std::chrono::milliseconds(static_cast<std::chrono::milliseconds::rep>(value));
        } else {
            if (value > std::numeric_limits<std::size_t>::max()) throw Error("sync count is too large");
            if (flag == 1) limits.max_blocks = static_cast<std::size_t>(value);
            else limits.max_bytes = static_cast<std::size_t>(value);
        }
    }
    return limits;
}

const char* sync_stop_name(SyncStop stop) {
    switch (stop) {
    case SyncStop::complete: return "complete";
    case SyncStop::block_limit: return "block_limit";
    case SyncStop::byte_limit: return "byte_limit";
    case SyncStop::time_limit: return "time_limit";
    }
    throw Error("unknown synchronization result");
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
        bool plaintext = false;
        int passphrase_fd = -1;
        while (index < argc) {
            const std::string_view option = argv[index];
            if (option == "--datadir") {
                if (!directory.empty() || ++index >= argc) throw Error("--datadir needs one directory");
                directory = argv[index++];
                if (directory.empty()) throw Error("--datadir cannot be empty");
            } else if (option == "--plaintext-regtest") {
                if (plaintext) throw Error("Duplicate --plaintext-regtest");
                plaintext = true;
                ++index;
            } else if (option == "--passphrase-fd") {
                if (passphrase_fd >= 0 || ++index >= argc) throw Error("--passphrase-fd needs one descriptor");
                const auto fd = integer(argv[index++]);
                if (fd > static_cast<std::uint64_t>(std::numeric_limits<int>::max()))
                    throw Error("Invalid passphrase descriptor");
                passphrase_fd = static_cast<int>(fd);
            } else break;
        }
        if (plaintext && passphrase_fd >= 0) throw Error("Plaintext fixtures do not use a passphrase");
        if (index == argc || std::string_view(argv[index]) == "--help") {
            usage(); return 0;
        }
        const std::string command = argv[index++];
        if (command == "--version") {
            std::cout << "CupidCoin Core 0.1.0\n" << crypto_version()
                      << "\nSQLite " << sqlite3_libversion() << '\n'; return 0;
        }
        require_crypto();
        auto need = [&](int minimum, int maximum) {
            if (argc-index < minimum || argc-index > maximum)
                throw Error("wrong argument count; use --help");
        };
        if (command == "relay") {
            need(2,2);
            const auto endpoint = endpoint_argument(argv[index]);
            endpoint.require_peer();
            const auto tx = decode_transaction(read_file(argv[index+1], MAX_TX_BYTES));
            std::cout << hex(relay_transaction(tx, endpoint)) << '\n';
            return 0;
        }
        if (command == "serve" || command == "sync") {
            const bool syncing = command == "sync";
            need(1, syncing ? 7 : 1);
            const auto endpoint = endpoint_argument(argv[index]);
            SyncLimits limits;
            if (syncing) {
                endpoint.require_peer();
                limits = sync_limits(argc, argv, index + 1);
                validate_sync_limits(limits);
            }
            // Validate all network arguments before Node can create or recover files.
            if (directory.empty()) directory = default_directory();
            Node node(directory);
            if (syncing) {
                const auto result = sync_peer(node, endpoint, limits);
                std::cout << "{\"new_blocks\":" << result.new_blocks << ",\"height\":"
                          << node.chain().tip_header().height << ",\"stop\":\"" << sync_stop_name(result.stop)
                          << "\",\"charged_bytes\":" << result.charged_bytes << "}\n";
            } else {
                std::cout << "Starting regtest peer listener at " << endpoint.to_string() << std::endl;
                serve(node, endpoint);
            }
            return 0;
        }
        if (command == "reindex") need(0,0);
        if (directory.empty()) directory = default_directory();
        const auto legacy_path = directory / "wallet.pem";
        const auto wallet_path = directory / "wallet.cpw";
        // Call only while the wallet lock is held, including from node commands.
        const auto read_wallet = [&]() {
            if (plaintext) {
                if (wallet_exists(wallet_path)) throw Error("Encrypted wallet exists; remove --plaintext-regtest");
                return KeyPair::load(legacy_path);
            }
            if (!wallet_exists(wallet_path) && wallet_exists(legacy_path))
                throw Error("Legacy wallet found; use wallet-migrate or explicit --plaintext-regtest");
            Passphrase passphrase;
            read_passphrase(passphrase_fd, passphrase, false);
            return KeyPair::load_encrypted(wallet_path, passphrase.value());
        };
        const bool wallet_command = command == "init" || command == "address" ||
            command == "wallet-backup" || command == "wallet-restore" || command == "wallet-migrate";
        if (wallet_command) {
            const bool file_argument = command == "wallet-backup" || command == "wallet-restore";
            need(file_argument ? 1 : 0, file_argument ? 1 : 0);
            if (plaintext && (file_argument || command == "wallet-migrate"))
                throw Error("Wallet backup, migration and restore require encryption");
            if (file_argument) {
                const std::filesystem::path file(argv[index]);
                if (file.empty() || file.filename().empty() || file.filename() == "." || file.filename() == "..")
                    throw Error("Wallet file argument must name a file");
            }
            // This lock protects both wallet names without loading or touching
            // chainstate, the legacy block log, or pending transactions.
            const wallet_file::Lock lock(directory);
            if (command == "init") {
                if (plaintext) {
                    if (wallet_exists(wallet_path)) throw Error("Encrypted wallet exists; remove --plaintext-regtest");
                    if (!wallet_exists(legacy_path)) KeyPair::generate().save(legacy_path);
                    std::cout << address(KeyPair::load(legacy_path).owner()) << '\n';
                } else if (wallet_exists(wallet_path)) {
                    std::cout << address(read_wallet().owner()) << '\n';
                } else {
                    if (wallet_exists(legacy_path)) throw Error("Legacy wallet found; use wallet-migrate");
                    Passphrase passphrase;
                    read_passphrase(passphrase_fd, passphrase, true);
                    const auto key = KeyPair::generate();
                    key.save_encrypted(wallet_path, passphrase.value());
                    std::cout << address(key.owner()) << '\n';
                }
            } else if (command == "wallet-migrate" || command == "wallet-restore") {
                const bool restore = command == "wallet-restore";
                if (wallet_exists(wallet_path) || (restore && wallet_exists(legacy_path)))
                    throw Error("Wallet destination already exists");
                const auto source = restore ? std::filesystem::path(argv[index]) : legacy_path;
                Passphrase passphrase;
                read_passphrase(passphrase_fd, passphrase, !restore);
                const auto key = restore ? KeyPair::load_encrypted(source, passphrase.value()) : KeyPair::load(source);
                key.save_encrypted(wallet_path, passphrase.value());
                if (!restore) std::cerr << "Legacy wallet.pem is still plaintext. Protect it and retire it separately after verifying your backup.\n";
                std::cout << address(key.owner()) << '\n';
            } else if (command == "wallet-backup") {
                Passphrase passphrase;
                read_passphrase(passphrase_fd, passphrase, false);
                const auto key = KeyPair::load_encrypted(wallet_path, passphrase.value());
                key.save_encrypted(argv[index], passphrase.value());
                std::cout << address(key.owner()) << '\n';
            } else {
                std::cout << address(read_wallet().owner()) << '\n';
            }
            return 0;
        }
        Node node(directory, {}, command == "reindex" ? ChainstateMode::reindex : ChainstateMode::normal);
        const auto load_wallet = [&]() {
            const wallet_file::Lock lock(directory);
            return read_wallet();
        };
        if (command == "info" || command == "verify" || command == "reindex") {
            need(0,0);
            if (command == "verify") node.verify();
            print_info(node);
        } else if (command == "balance") {
            need(0,1);
            const auto owner = index == argc ? load_wallet().owner() : parse_address(argv[index]);
            std::cout << "{\"confirmed\":\"" << format_amount(node.balance(owner))
                      << "\",\"mature_next_block\":\"" << format_amount(node.balance(owner,true)) << "\"}\n";
        } else if (command == "mine") {
            need(1,2);
            const auto count = integer(argv[index]);
            if (count == 0 || count > 10'000) throw Error("mine count must be in 1..10000");
            const auto owner = argc-index == 2 ? parse_address(argv[index+1]) : load_wallet().owner();
            for (std::uint64_t i=0; i<count; ++i) node.mine(owner);
            print_info(node);
        } else if (command == "send" || command == "create-payment") {
            const bool file = command == "create-payment";
            need(file ? 4 : 3, file ? 4 : 3);
            const auto tx = node.payment(load_wallet(), parse_address(argv[index]),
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
            write_file_new(argv[index+1], encode_block(node.block(id)));
        } else if (command == "import-block") {
            need(1,1);
            node.accept_block(decode_block(read_file(argv[index],MAX_BLOCK_BYTES)));
            print_info(node);
        } else {
            throw Error("unknown command or network option; use --help");
        }
        return 0;
    } catch (const std::exception& e) {
        std::cerr << "cupidcoin: " << e.what() << '\n';
        return 1;
    }
}
