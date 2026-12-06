// Copyright (c) 2026 The CupidCoin developers. Distributed under the MIT license.
#include "cupid/network.hpp"
#include "peer_cache.hpp"
#include "dns_bootstrap.hpp"
#include "wallet_file.hpp"
#include "cupid/wallet_history.hpp"
#include "cupid/wallet_history_index.hpp"
#include "cupid/hd_wallet.hpp"
#include "cupid/amount.hpp"
#include "cupid/fee_estimate.hpp"
#include "cupid/local_rpc.hpp"
#include "local_rpc_runtime.hpp"
#include "mining_work_cli.hpp"
#include "restart_metadata_cli.hpp"
#include "watch_cli.hpp"
#include <openssl/crypto.h>
#include <openssl/ui.h>
#include <sqlite3.h>
#include <algorithm>
#include <cerrno>
#include <charconv>
#include <cstdlib>
#include <cstring>
#include <filesystem>
#include <fstream>
#include <iomanip>
#include <iostream>
#include <limits>
#include <linux/magic.h>
#include <signal.h>
#include <sstream>
#include <string_view>
#include <sys/socket.h>
#include <sys/stat.h>
#include <sys/sysmacros.h>
#include <sys/vfs.h>
#include <utility>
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

EconomicalPaymentPolicy payment_policy(char** fields) {
    const auto inputs = integer(fields[4]);
    if (inputs == 0 || inputs > MAX_INPUTS) throw Error("invalid economical payment input limit");
    const std::string_view mode(fields[5]);
    if (mode != "spend" && mode != "consolidate") throw Error("payment policy mode must be spend or consolidate");
    const EconomicalPaymentPolicy policy{integer(fields[0]), integer(fields[1]),
        parse_amount(fields[2]), parse_amount(fields[3]), static_cast<std::size_t>(inputs), mode == "consolidate"};
    (void)wallet_fee_costs(policy);
    return policy;
}

std::filesystem::path default_directory(std::uint32_t network = REGTEST_NETWORK) {
    if (const char* xdg = std::getenv("XDG_DATA_HOME"); xdg && *xdg)
        return std::filesystem::path(xdg) / "cupidcoin" / test_network_name(network);
    if (const char* home = std::getenv("HOME"); home && *home)
        return std::filesystem::path(home) / ".local" / "share" / "cupidcoin" / test_network_name(network);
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
        "CupidCoin Core 0.1.0 (experimental test networks)\n"
        "Usage: cupidcoin [--network regtest|private-test|testnet-v1] [--datadir DIRECTORY]\n"
        "                 [--restart-anchor BLOCKS:DIGEST] [--allow-omitted-bodies] [--disk-selected-state]\n"
        "                 [--indexed-chain-metadata]\n"
        "                 [--verified-metadata-restart ARTIFACT DESCRIPTOR DIGEST MAX_NODES MAX_BYTES]\n"
        "                 [--passphrase-fd FD | --plaintext-regtest] COMMAND [ARGS]\n\n"
        "init                              Create or unlock an encrypted single-key wallet\n"
        "wallet-migrate                    Encrypt an existing wallet.pem without deleting it\n"
        "wallet-backup FILE                Write a new encrypted backup with the same passphrase\n"
        "wallet-restore FILE               Restore an encrypted backup into an empty wallet directory\n"
        "wallet-passphrase-change          Re-encrypt the wallet with a confirmed new passphrase\n"
        "hd-init FILE                      Create a separate encrypted deterministic wallet\n"
        "hd-state FILE                     Show authenticated receiving and change counts\n"
        "hd-rotate-passphrase FILE         Change the passphrase of an existing encrypted vault\n"
        "hd-submission FILE                Inspect unresolved signed submission and issuance bounds\n"
        "hd-export-submission FILE TXID TXFILE  Export the exact saved signed transaction\n"
        "hd-abandon-submission FILE TXID   Explicitly remove tracking after recording issuance bounds\n"
        "hd-address FILE receive|change    Issue a new address and persist its index\n"
        "hd-owners FILE PURPOSE START COUNT   Export issued owner addresses\n"
        "hd-recovery-owners FILE PURPOSE START COUNT   Preview owners for recovery scans\n"
        "hd-recovery-scan FILE RECEIVE CHANGE [TIP]   Scan explicit index ranges at one selected tip\n"
        "hd-recovery-scan-indexed FILE RECEIVE CHANGE [TIP]   Use verified persistent history for recovery\n"
        "hd-recovery-scan-rpc FILE RECEIVE CHANGE [TIP]   Scan via the running local node\n"
        "hd-advance-recovery FILE RECEIVE CHANGE   Record independently established next indices\n"
        "hd-resume-issuance FILE RECEIVE CHANGE   Private-test: confirm independent bounds and resume issuance\n"
        "hd-backup FILE BACKUP             Re-encrypt a deterministic wallet snapshot\n"
        "hd-restore BACKUP FILE            Restore an encrypted deterministic wallet\n"
        "hd-send FILE RECIPIENT AMOUNT FEE  Sign and queue a multi-address wallet payment\n"
        "hd-replace-pending FILE CHANGE_INDEX OLD_ID NEW_ID RECIPIENT AMOUNT NEW_FEE\n"
        "hd-create-payment FILE RECIPIENT AMOUNT FEE TXFILE  Sign a multi-address payment into a file\n"
        "hd-prepare-payment CHANGE RECIPIENT AMOUNT FEE REQUEST OWNER...  Prepare from public owners\n"
        "hd-prepare-payment CHANGE RECIPIENT AMOUNT FEE REQUEST --owners-file FILE  Read one public address per line\n"
        "hd-prepare-payment-rate CHANGE RECIPIENT AMOUNT RATE REQUEST OWNER...  Review a payment at atomic units per framed kB\n"
        "hd-prepare-vault-rate FILE RECIPIENT AMOUNT RATE REQUEST  Reserve change and prepare an unsigned rate payment\n"
        "hd-prepare-payment-policy CHANGE RECIPIENT AMOUNT POLICY REQUEST OWNER...\n"
        "hd-prepare-vault-policy FILE RECIPIENT AMOUNT POLICY REQUEST  Reserve change and prepare an unsigned economical payment\n"
        "hd-sign-payment FILE CHANGE_INDEX REQUEST TXID RECIPIENT AMOUNT FEE TXFILE  Sign offline\n"
        "hd-migrate-payment CPW HD AMOUNT FEE TXFILE   Sign a transfer to a new HD receiving address\n"
        "address [legacy|bech32m]           Print this wallet's regtest address (default: legacy)\n"
        "owner-address HASH                Encode a public commitment for the selected test network\n"
        "info                              Show the persisted accepted chain state\n"
        "chain-anchors TIP HEIGHT...       Query 1..8 distinct heights on the expected selected chain\n"
        "balance [ADDRESS]                 Show confirmed and next-block mature funds\n"
        "history ADDRESS FIRST COUNT [TIP] Scan up to 16 selected blocks for address activity\n"
        "history-indexed ADDRESS FIRST COUNT [TIP]  Use verified persistent confirmed history\n"
        "pending-history ADDRESS           Show current local pending address activity\n"
        "transaction-status TXID           Check the selected chain and local pool for an exact ID\n"
        "payment-status TXFILE TXID        Check a saved payment and its inputs\n"
        "watch-balance ADDRESS...          Aggregate confirmed funds for 1..256 owners\n"
        "watch-history FIRST COUNT ADDRESS...  Scan confirmed history for those owners\n"
        "watch-history --cursor TOKEN COUNT ADDRESS...  Continue at the same selected tip\n"
        "watch-history-indexed FIRST COUNT ADDRESS...  Use verified persistent history (same cursor syntax)\n"
        "watch-pending ADDRESS...          Aggregate current local pending activity\n"
        "watch-utxos COUNT ADDRESS...      List up to 128 selected coins for those owners\n"
        "watch-utxos --cursor TOKEN COUNT ADDRESS...  Continue at the same selected tip\n"
        "watch-utxos-economical RATE FUTURE_RATE [--cursor TOKEN] COUNT ADDRESS...  Assess displayed UTXOs\n"
        "fee-observe [BLOCKS] [TIP]        Observe fees in up to 16 selected blocks\n"
        "fee-estimate TARGET [TIP]         Estimate a local confirmation rate for 1..24 blocks\n"
        "fee-quote INPUTS OUTPUTS RATE     Quote fee at RATE atomic units per 1000 bytes\n"
        "wallet-fee-costs RATE FUTURE_RATE  Display marginal input cost, dust and viable change thresholds\n"
        "mine COUNT [ADDRESS]              Mine local blocks (1..10000)\n"
        "mine-worker COUNT                 Mine on a running node (0 until stopped)\n"
        "mining-work fetch FILE            Export the retained mining header\n"
        "mining-work allocate FILE         Export a disjoint range of the retained job\n"
        "mining-work inspect FILE          Inspect exported work for this profile\n"
        "mining-work fetch-template FILE   Export the complete retained block template\n"
        "mining-work inspect-template FILE Inspect the committed transactions and payout\n"
        "mining-work review-template FILE JOB PARENT ADDRESS ATOMS WORK\n"
        "mining-work search FILE JOB PARENT FIRST COUNT PROOF\n"
        "mining-work prove FILE JOB PARENT NONCE PROOF\n"
        "mining-work seal-template TEMPLATE PROOF JOB PARENT BLOCK\n"
        "mining-work submit FILE PROOF JOB PARENT\n"
        "mining-work submit-range FILE PROOF JOB PARENT EPOCH FIRST\n"
        "send ADDRESS AMOUNT FEE           Sign and queue a payment; decimal coin units\n"
        "create-payment ADDRESS AMOUNT FEE FILE  Sign a transaction into a new file\n"
        "prepare-payment OWNER RECIPIENT AMOUNT FEE FILE  Prepare an unsigned payment without a wallet\n"
        "inspect-payment REQUEST [RATE]    Check parent hashes and exact payment details, optionally verify rate\n"
        "prepare-fee-bump REQUEST OLD_ID NEW_FEE FILE  Prepare a replacement using the original change\n"
        "prepare-pending-fee-bump OLD_ID CHANGE RECIPIENT AMOUNT NEW_FEE FILE [--single-owner]\n"
        "                                  Prepare a replacement from this node's pending payment\n"
        "inspect-payment-policy REQUEST POLICY  Verify an unsigned request against an independent fee policy\n"
        "sign-payment REQUEST TXID RECIPIENT AMOUNT FEE FILE  Sign a reviewed request without a node\n"
        "submit FILE [TXID]                Validate and queue a transaction file\n"
        "replace-pending FILE OLD_ID NEW_ID FEE  Explicitly replace one pending payment with reviewed signed bytes\n"
        "export-block HASH FILE            Export an accepted block to a new file\n"
        "import-block FILE                 Validate and store a block\n"
        "serve ENDPOINT                    Serve blocks and transactions at a numeric address\n"
        "run [--listen ENDPOINT]... [--connect ENDPOINT]... [--remember-peers] [--local-rpc]\n"
        "                                  Serve and repeatedly sync until SIGINT or SIGTERM\n"
        "resolve-seed HOSTNAME:PORT        List numeric testnet-v1 bootstrap candidates\n"
        "sync ENDPOINT [--max-blocks N] [--max-bytes N] [--max-time-ms N] [--stage-losing-forks]\n"
        "                                  Fetch a bounded batch from a peer; repeat to resume\n"
        "relay ENDPOINT FILE [TXID]        Send a transaction to a numeric peer\n"
        "rpc-serve                         Own the local node and serve same-UID Unix RPC until SIGINT/SIGTERM\n"
        "rpc-info                          Query the running local node\n"
        "rpc-collect-private-indexes [SECONDS]  Reclaim private index nodes; wait 1..300 seconds (default 300)\n"
        "rpc-transaction-status TXID       Check an exact ID on the running node\n"
        "rpc-payment-status TXFILE TXID    Check a saved payment on the running node\n"
        "rpc-watch-balance|rpc-watch-history|rpc-watch-pending|rpc-watch-utxos|rpc-watch-utxos-economical\n"
        "                                  Same arguments and output as corresponding watch commands\n"
        "rpc-prepare-payment OWNER RECIPIENT AMOUNT FEE FILE  Prepare a single-owner request on regtest\n"
        "rpc-hd-prepare-payment CHANGE RECIPIENT AMOUNT FEE REQUEST OWNER...  Prepare a multi-owner request\n"
        "rpc-hd-prepare-batches TIP CHANGE RECIPIENT AMOUNT FEE REQUEST OWNER...  Prepare a bounded owner manifest\n"
        "rpc-hd-prepare-batches TIP CHANGE RECIPIENT AMOUNT FEE REQUEST --owners-file FILE\n"
        "rpc-hd-prepare-batches-rate TIP CHANGE RECIPIENT AMOUNT RATE REQUEST OWNER...  Review a payment at atomic units per framed kB\n"
        "rpc-hd-prepare-batches-policy TIP CHANGE RECIPIENT AMOUNT POLICY REQUEST OWNER...\n"
        "rpc-fee-observe [BLOCKS] [TIP]    Observe recent selected-chain fees over local RPC\n"
        "rpc-fee-estimate TARGET [TIP]     Query local confirmation evidence over RPC\n"
        "rpc-submit FILE TXID              Submit signed transaction with mandatory reviewed ID\n"
        "rpc-replace-pending FILE OLD_ID NEW_ID FEE  Explicitly replace a pending payment on the running node\n"
        "rpc-prepare-pending-fee-bump OLD_ID CHANGE RECIPIENT AMOUNT NEW_FEE FILE [--single-owner]\n"
        "                                  Prepare a replacement from the running node's pending payment\n"
        "verify                            Fully validate stored blocks and compare chainstate\n"
        "reindex                           Rebuild chainstate by validating stored blocks\n"
        "enable-branch-state               Validate history and enable persistent branch roots\n"
        "enable-block-metadata             Validate history and persist independent block metadata\n"
        "separate-block-bodies             Move retained bodies into a separate table in schema v5\n"
        "enable-undo-omissions             Enable checked undo markers in schema v6\n"
        "omit-undo BLOCK_ID [BLOCK_ID...]  Replace checked undo records on a stopped schema-v6 node\n"
        "restart-anchor                    Print a local validated-prefix commitment\n"
        "export-metadata-restart ARTIFACT DESCRIPTOR MAX_NODES MAX_BYTES\n"
        "                                  Export a verified exact-generation cache; print the descriptor digest\n"
        "collect-branch-garbage [MAX-REMOVALS] Verify all branch roots and remove unreachable nodes\n"
        "--version                         Print the core and dependency versions\n\n"
        "Retain restart anchors independently from your own validated local history.\n"
        "Never use an anchor from a peer or untrusted database. An older anchor cannot\n"
        "detect loss of its unanchored suffix. A mismatch fails; omit --restart-anchor\n"
        "for ordinary startup validation.\n"
        "--allow-omitted-bodies accepts checked omissions inside a supplied local\n"
        "restart anchor on schema v5 or later. Full verification still needs every body.\n"
        "An anchor allows checked undo omissions in schema v6 and later.\n"
        "On schema v7 it also allows checked historical branch tree omissions inside its prefix.\n"
        "omit-undo requires --restart-anchor and all canonical block bodies.\n"
        "collect-branch-garbage accepts a local anchor and replays the suffix.\n"
        "Opening a v7 store with omitted branch trees requires a covering local anchor.\n"
        "--disk-selected-state is experimental and requires an activated schema-v3 database.\n"
        "--indexed-chain-metadata uses an experimental authenticated metadata index on an\n"
        "existing activated schema-v3 database; it can combine with both startup options.\n"
        "--verified-metadata-restart requires both indexed metadata and disk-selected state,\n"
        "schema v3, an independently retained digest, and no restart anchor. It performs full\n"
        "startup validation; a missing or stale artifact rejects the open. Export requires two\n"
        "new paths outside the node directory and explicit node/file byte limits.\n"
        "POLICY is RATE FUTURE_RATE MAX_FEE MAX_EXCESS MAX_INPUTS spend|consolidate.\n"
        "Rates are integer atomic units per 1,000 framed bytes; fee limits are decimal coins.\n"
        "ENDPOINT is PORT (127.0.0.1), IPv4:PORT, or [IPv6]:PORT. Ports are 1..65535.\n"
        "IPv6 listeners accept IPv6 only. Wildcard addresses are for listening only.\n"
        "Peer endpoints are numeric; scoped/link-local IPv6 addresses are unsupported.\n"
        "Resolve an explicit DNS seed separately on testnet-v1; no seeds are built in.\n"
        "Run accepts one listener per family and up to 64 distinct peers. Its options are:\n"
        "  --sync-only ENDPOINT (explicit pull-only peer, no discovery or outbound offers)\n"
        "  --remember-peers (restore previously completed peers from the data directory)\n"
        "  --discover-port PORT [--advertise ENDPOINT]... (solicited public-address exchange)\n"
        "  --remember-discovered-peers (keep verified learned routes across restarts)\n"
        "  --local-rpc (serve same-UID Unix RPC alongside peers)\n"
        "  --mine-to ADDRESS (serve Unix mining jobs alongside peers)\n"
        "  --announce-blocks (offer accepted blocks to outbound peers)\n"
        "  --max-outbound N --max-peers N --max-buffer-bytes N --max-accepts-per-second N\n"
        "  --max-blocks N --max-bytes N --max-time-ms N (per synchronization pass)\n"
        "  --refresh-ms N --limit-interval-ms N --retry-initial-ms N --retry-max-ms N\n"
        "Run status reporting is bounded: slow output can omit records, and shutdown\n"
        "does not wait for output pipes to drain.\n"
        "One coin = 100000000 units. Regtest rewards mature after 100 blocks.\n"
        "Regtest is the default. private-test is for isolated integration tests.\n"
        "testnet-v1 uses a separate ASERT chain with valueless test coins.\n"
        "Private-test requires explicit addresses for mining and balances and supports network-bound\n"
        "HD vaults and multi-owner payment requests. Single-key wallets remain regtest-only.\n"
        "Private-test backup copies suspend issuance and signing until explicitly resumed.\n"
        "Neither test network has monetary value.\n"
        "Use a Linux filesystem for wallet permissions.\n"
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
        if (option == "--stage-losing-forks") {
            if (limits.stage_losing_forks) throw Error("sync option cannot repeat");
            limits.stage_losing_forks = true;
            continue;
        }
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

RunOptions run_options(int argc, char** argv, int index, bool& remember_peers, std::uint32_t network) {
    RunOptions options;
    unsigned seen = 0;
    const auto count_value = [](std::uint64_t value) {
        if (value > std::numeric_limits<std::size_t>::max()) throw Error("run count is too large");
        return static_cast<std::size_t>(value);
    };
    const auto duration_value = [](std::uint64_t value) {
        if (value > static_cast<std::uint64_t>(std::chrono::milliseconds::max().count()))
            throw Error("run duration is outside the supported range");
        return std::chrono::milliseconds(static_cast<std::chrono::milliseconds::rep>(value));
    };
    while (index < argc) {
        const std::string_view option(argv[index++]);
        if (option == "--local-rpc") {
            if (options.local_rpc) throw Error("--local-rpc cannot repeat");
            options.local_rpc = true;
            continue;
        }
        if (option == "--mine-to") {
            if (options.mining_owner || index == argc) throw Error("--mine-to needs one reward address");
            options.mining_owner = parse_address(argv[index++], network);
            continue;
        }
        if (option == "--remember-peers") {
            if (remember_peers) throw Error("--remember-peers cannot repeat");
            remember_peers = true;
            continue;
        }
        if (option == "--remember-discovered-peers") {
            if (options.remember_discovered) throw Error("--remember-discovered-peers cannot repeat");
            options.remember_discovered = true;
            continue;
        }
        if (option == "--announce-blocks") {
            if (options.announce_blocks) throw Error("--announce-blocks cannot repeat");
            options.announce_blocks = true;
            continue;
        }
        if (option == "--listen" || option == "--connect" || option == "--advertise" || option == "--sync-only") {
            if (index == argc) throw Error("run endpoint option needs one value");
            auto& endpoints = option == "--listen" ? options.listen :
                (option == "--advertise" ? options.advertise : options.connect);
            const auto maximum = option == "--connect" || option == "--sync-only" ? 64U : 2U;
            if (endpoints.size() == maximum) throw Error("run endpoint list exceeds its limit");
            endpoints.push_back(endpoint_argument(argv[index++]));
            if (option == "--sync-only") options.sync_only.push_back(endpoints.back());
            continue;
        }
        unsigned flag = 0;
        if (option == "--max-outbound") flag = 1;
        else if (option == "--max-peers") flag = 2;
        else if (option == "--max-buffer-bytes") flag = 4;
        else if (option == "--max-blocks") flag = 8;
        else if (option == "--max-bytes") flag = 16;
        else if (option == "--max-time-ms") flag = 32;
        else if (option == "--refresh-ms") flag = 64;
        else if (option == "--limit-interval-ms") flag = 128;
        else if (option == "--retry-initial-ms") flag = 256;
        else if (option == "--retry-max-ms") flag = 512;
        else if (option == "--discover-port") flag = 1024;
        else if (option == "--max-accepts-per-second") flag = 2048;
        else throw Error("unknown run option");
        if (index == argc || (seen & flag) != 0)
            throw Error("run option needs one value and cannot repeat");
        seen |= flag;
        const auto value = integer(argv[index++]);
        switch (flag) {
        case 1: options.max_outbound = count_value(value); break;
        case 2: options.service.max_peers = count_value(value); break;
        case 4: options.service.max_buffer_bytes = count_value(value); break;
        case 8: options.sync.max_blocks = count_value(value); break;
        case 16: options.sync.max_bytes = count_value(value); break;
        case 32: options.sync.max_duration = duration_value(value); break;
        case 64: options.refresh_interval = duration_value(value); break;
        case 128: options.limit_interval = duration_value(value); break;
        case 256: options.retry_initial = duration_value(value); break;
        case 512: options.retry_max = duration_value(value); break;
        case 1024:
            if (value < 1024 || value > 65535) throw Error("discovery port must be in 1024..65535");
            options.discovery_port = static_cast<std::uint16_t>(value);
            break;
        case 2048: options.service.max_accepts_per_second = count_value(value); break;
        default: throw Error("unknown run option state");
        }
    }
    validate_run_options(options, remember_peers);
    return options;
}

volatile sig_atomic_t run_signal_descriptor = -1;

extern "C" void notify_run_stop(int) {
    const int saved_errno = errno;
    const auto descriptor = run_signal_descriptor;
    if (descriptor >= 0) {
        const unsigned char notification = 1;
        while (::write(static_cast<int>(descriptor), &notification, 1) < 0 && errno == EINTR) {}
        // A full pipe already contains a stop notification. Its reader remains
        // alive until both handlers have been restored with these signals blocked.
    }
    errno = saved_errno;
}

/** Keep the CLI's signal handler away from reused descriptors and Node teardown. */
class RunSignals {
public:
    explicit RunSignals(const RunControl& control) {
        const int descriptor = control.signal_write_fd();
        if (descriptor < 0 || descriptor > std::numeric_limits<sig_atomic_t>::max())
            throw Error("runtime stop descriptor is outside the signal-safe range");
        if (::sigemptyset(&signals_) != 0 || ::sigaddset(&signals_, SIGINT) != 0 ||
            ::sigaddset(&signals_, SIGTERM) != 0 || ::sigaddset(&signals_, SIGPIPE) != 0)
            throw Error("cannot construct runtime stop signal set");
        sigset_t previous_mask{};
        if (::sigprocmask(SIG_BLOCK, &signals_, &previous_mask) != 0)
            throw Error("cannot block runtime stop signals");

        struct sigaction action{};
        action.sa_handler = notify_run_stop;
        action.sa_mask = signals_;
        action.sa_flags = SA_RESTART;
        int failure = 0;
        bool installed_int = false;
        bool installed_term = false;
        bool installed_pipe = false;
        if (::sigaction(SIGINT, nullptr, &previous_int_) != 0 ||
            ::sigaction(SIGTERM, nullptr, &previous_term_) != 0 ||
            ::sigaction(SIGPIPE, nullptr, &previous_pipe_) != 0) {
            failure = errno;
        } else {
            run_signal_descriptor = static_cast<sig_atomic_t>(descriptor);
            if (::sigaction(SIGINT, &action, nullptr) != 0) failure = errno;
            else {
                installed_int = true;
                if (::sigaction(SIGTERM, &action, nullptr) != 0) failure = errno;
                else {
                    installed_term = true;
                    action.sa_handler = SIG_IGN;
                    if (::sigaction(SIGPIPE, &action, nullptr) != 0) failure = errno;
                    else installed_pipe = true;
                }
            }
        }
        if (failure != 0) {
            run_signal_descriptor = -1;
            if ((installed_pipe && ::sigaction(SIGPIPE, &previous_pipe_, nullptr) != 0) ||
                (installed_term && ::sigaction(SIGTERM, &previous_term_, nullptr) != 0) ||
                (installed_int && ::sigaction(SIGINT, &previous_int_, nullptr) != 0) ||
                ::sigprocmask(SIG_SETMASK, &previous_mask, nullptr) != 0)
                std::terminate();
            throw Error(std::string("cannot install runtime stop handlers: ") + std::strerror(failure));
        }
        active_ = true;
        if (::sigprocmask(SIG_SETMASK, &previous_mask, nullptr) != 0) std::terminate();
    }
    ~RunSignals() {
        if (!active_) return;
        sigset_t previous_mask{};
        if (::sigprocmask(SIG_BLOCK, &signals_, &previous_mask) != 0) std::terminate();
        run_signal_descriptor = -1;
        // Continuing after a failed restoration could leave a handler targeting
        // a descriptor that later belongs to another resource. Fail closed.
        if (::sigaction(SIGPIPE, &previous_pipe_, nullptr) != 0 ||
            ::sigaction(SIGTERM, &previous_term_, nullptr) != 0 ||
            ::sigaction(SIGINT, &previous_int_, nullptr) != 0 ||
            ::sigprocmask(SIG_SETMASK, &previous_mask, nullptr) != 0)
            std::terminate();
    }
    RunSignals(const RunSignals&) = delete;
    RunSignals& operator=(const RunSignals&) = delete;
private:
    sigset_t signals_{};
    struct sigaction previous_int_{};
    struct sigaction previous_term_{};
    struct sigaction previous_pipe_{};
    bool active_ = false;
};

void run_mining_worker(const std::filesystem::path& directory, const ConsensusParams& params,
                       std::uint64_t count) {
    const auto genesis = block_id(genesis_block(params).header);
    const LocalRpcClient connection(directory);
    RunControl control;
    const RunSignals signals(control);
    constexpr std::uint64_t batch_limit = 65'536;
    const bool continuous = count == 0;
    std::optional<Hash> current_job;
    BlockHeader candidate;
    std::uint64_t batches = 0;
    while ((continuous || count != 0) && !control.stop_requested()) {
        const auto fresh = connection.mining_header(params.network, genesis);
        const auto job_id = block_id(fresh);
        if (current_job != job_id) {
            current_job = job_id;
            candidate = fresh;
            batches = 0;
        }
        if (control.stop_requested()) return;
        ++batches;
        if (!search_header(candidate, params, batch_limit) || control.stop_requested()) continue;
        const auto accepted = connection.submit_mining_proof(candidate, genesis);
        if (!accepted) {
            current_job.reset();
            continue;
        }
        std::cout << "{\"height\":" << candidate.height << ",\"block\":\"" << hex(*accepted)
                  << "\",\"nonce\":" << candidate.nonce << ",\"batches\":" << batches << "}" << std::endl;
        if (!std::cout) throw Error("cannot write mining worker result");
        if (!continuous) --count;
    }
}

/** Reporting must not keep the owner waiting on pipes, sockets or devpts slaves. One
 * unfinished record is retained per stream; later records can be omitted.
 * This does not bound operating-system delays for regular files or devices.
 */
class RunOutput {
public:
    explicit RunOutput(int descriptor) : descriptor_(descriptor), structured_(descriptor == STDOUT_FILENO) {
        const auto flags = ::fcntl(descriptor, F_GETFL);
        if (flags < 0) {
            if (errno == EBADF) { disabled_ = true; return; }
            throw Error("cannot inspect runtime output descriptor");
        }
        const auto access = flags & O_ACCMODE;
        if (access != O_WRONLY && access != O_RDWR) { disabled_ = true; return; }
        struct stat original{};
        if (::fstat(descriptor, &original) != 0) throw Error("cannot inspect runtime output type");
        if (S_ISREG(original.st_mode)) return; // Preserve the inherited file offset and append mode.
        if (S_ISSOCK(original.st_mode)) { socket_ = true; return; }
        const bool fifo = S_ISFIFO(original.st_mode);
        bool pty_slave = false;
        if (S_ISCHR(original.st_mode)) {
            struct statfs filesystem{};
            if (::fstatfs(descriptor, &filesystem) != 0) throw Error("cannot inspect runtime output filesystem");
            if (filesystem.f_type == DEVPTS_SUPER_MAGIC) {
                if (::major(original.st_rdev) == 5 && ::minor(original.st_rdev) == 2)
                    throw Error("runtime reporting needs the pseudo-terminal slave, not its master");
                pty_slave = true;
            }
        }
        // Other devices keep their original semantics. Reopening aliases such
        // as /dev/tty or /dev/console can silently select a different terminal.
        if (!fifo && !pty_slave) return;

        // F_SETFL on an inherited descriptor would also change a parent's or
        // sibling's open file description. Linux proc reopening creates an
        // independent description for these pipes/PTY slaves; dup alone does not.
        const auto path = "/proc/self/fd/" + std::to_string(descriptor);
        int independent = ::open(path.c_str(), O_WRONLY | O_NONBLOCK | O_CLOEXEC | O_NOCTTY);
        if (independent < 0) {
            if (fifo && errno == ENXIO) { disabled_ = true; return; }
            throw Error("cannot reopen runtime output through /proc/self/fd");
        }
        if (independent < 3) {
            const int promoted = ::fcntl(independent, F_DUPFD_CLOEXEC, 3);
            ::close(independent);
            if (promoted < 0) throw Error("cannot reserve a private runtime output descriptor");
            independent = promoted;
        }
        struct stat reopened{};
        if (::fstat(independent, &reopened) != 0 || original.st_dev != reopened.st_dev ||
            original.st_ino != reopened.st_ino || original.st_rdev != reopened.st_rdev ||
            (original.st_mode & S_IFMT) != (reopened.st_mode & S_IFMT)) {
            ::close(independent);
            throw Error("runtime output identity changed while reopening it");
        }
        descriptor_ = independent;
        owned_ = true;
    }
    ~RunOutput() {
        // Shutdown discards queued reporting instead of waiting to drain it.
        if (owned_) ::close(descriptor_);
    }
    RunOutput(const RunOutput&) = delete;
    RunOutput& operator=(const RunOutput&) = delete;

    void emit(std::string_view record) noexcept {
        if (disabled_) return;
        std::size_t attempts = 8;
        flush(attempts);
        if (disabled_) return;
        if (size_ != 0 || record.size() > pending_.size()) { omit(); return; }
        if (omitted_ != 0) {
            // Keep notices structured on stdout and readable on stderr. No
            // allocation is needed, including while reporting an exception.
            std::array<char, 128> notice{};
            const std::string_view prefix = structured_ ?
                "{\"omitted_status_records\":" : "cupidcoin: omitted status records: ";
            auto cursor = std::copy(prefix.begin(), prefix.end(), notice.begin());
            const auto number = std::to_chars(cursor, notice.data() + notice.size() - 3, omitted_);
            cursor = number.ptr;
            if (structured_) *cursor++ = '}';
            *cursor++ = '\n';
            queue({notice.data(), static_cast<std::size_t>(cursor - notice.data())});
            omitted_ = 0;
            flush(attempts);
            if (size_ != 0) { omit(); return; }
        }
        if (disabled_) return;
        queue(record);
        flush(attempts);
    }
private:
    void omit() noexcept {
        if (omitted_ != std::numeric_limits<std::uint64_t>::max()) ++omitted_;
    }
    void queue(std::string_view record) noexcept {
        std::copy(record.begin(), record.end(), pending_.begin());
        offset_ = 0;
        size_ = record.size();
    }
    void flush(std::size_t& attempts) noexcept {
        while (size_ != 0 && attempts != 0 && !disabled_) {
            --attempts;
            const auto written = socket_ ?
                ::send(descriptor_, pending_.data() + offset_, size_ - offset_, MSG_DONTWAIT | MSG_NOSIGNAL) :
                ::write(descriptor_, pending_.data() + offset_, size_ - offset_);
            if (written < 0 && errno == EINTR) continue;
            if (written < 0 && (errno == EAGAIN || errno == EWOULDBLOCK)) return;
            if (written <= 0) { disabled_ = true; size_ = 0; return; }
            offset_ += static_cast<std::size_t>(written);
            if (offset_ == size_) { offset_ = 0; size_ = 0; }
        }
    }
    int descriptor_;
    bool structured_;
    bool owned_ = false;
    bool socket_ = false;
    bool disabled_ = false;
    std::array<char, 4096> pending_{};
    std::size_t offset_ = 0;
    std::size_t size_ = 0;
    std::uint64_t omitted_ = 0;
};

void report_run_error(RunOutput& output, std::string_view prefix, std::string_view error) noexcept {
    std::array<char, 3072> record{};
    std::size_t size = 0;
    const auto append = [&](std::string_view text) {
        const auto count = std::min(text.size(), record.size() - size);
        std::copy_n(text.data(), count, record.data() + size);
        size += count;
    };
    append(prefix.substr(0, 512));
    append(error.substr(0, 2048));
    if (error.size() > 2048) append("... [truncated]");
    append("\n");
    output.emit({record.data(), size});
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

void print_info(const Node& node, std::ostream& output = std::cout) {
    output << "{\"network\":\"" << test_network_name(node.chain().params().network)
              << "\",\"height\":" << node.chain().tip_header().height
              << ",\"tip\":\"" << hex(node.chain().tip())
              << "\",\"chainwork\":\"" << hex(node.chain().work())
              << "\",\"utxos\":" << node.chain().selected_counts().coins
              << ",\"stored_blocks\":" << node.chain().arrival_count()
              << ",\"mempool\":" << node.pending().size()
              << ",\"indexed_chain_metadata\":" << (node.chain().indexed_metadata() ? "true" : "false")
              << ",\"recovered_tail\":" << (node.recovered_tail() ? "true" : "false");
    if (const auto startup = node.startup_storage_report(); startup && startup->metadata_nodes_imported != 0)
        output << ",\"metadata_nodes_imported\":" << startup->metadata_nodes_imported;
    output << "}\n";
}
void print_history(const HistoryPage& page) {
    std::cout << "{\"tip\":\"" << hex(page.tip) << "\",\"tip_height\":" << page.tip_height
              << ",\"first_height\":" << page.first_height << ",\"next_height\":";
    if (page.next_height) std::cout << *page.next_height;
    else std::cout << "null";
    std::cout << ",\"entries\":[";
    bool first = true;
    for (const auto& entry : page.entries) {
        if (!first) std::cout << ',';
        first = false;
        std::cout << "{\"txid\":\"" << hex(entry.txid) << "\",\"block\":\"" << hex(entry.block)
                  << "\",\"height\":" << entry.height << ",\"confirmations\":" << entry.confirmations
                  << ",\"coinbase\":" << (entry.coinbase ? "true" : "false")
                  << ",\"received\":\"" << format_amount(entry.received)
                  << "\",\"spent\":\"" << format_amount(entry.spent) << "\"}";
    }
    std::cout << "]}\n";
}
void print_pending_history(const PendingHistory& history) {
    std::cout << "{\"tip\":\"" << hex(history.tip) << "\",\"tip_height\":" << history.tip_height
              << ",\"entries\":[";
    bool first = true;
    for (const auto& entry : history.entries) {
        if (!first) std::cout << ',';
        first = false;
        std::cout << "{\"txid\":\"" << hex(entry.txid)
                  << "\",\"received\":\"" << format_amount(entry.received)
                  << "\",\"spent\":\"" << format_amount(entry.spent) << "\"}";
    }
    std::cout << "]}\n";
}
void print_transaction_status_fields(const Hash& id, const TransactionObservation& observation) {
    constexpr std::array names{"unknown", "pending", "confirmed"};
    std::cout << "{\"txid\":\"" << hex(id) << "\",\"tip\":\"" << hex(observation.tip)
              << "\",\"tip_height\":" << observation.tip_height
              << ",\"status\":\"" << names.at(static_cast<std::size_t>(observation.status)) << '"';
}

void print_transaction_status(const Hash& id, const TransactionObservation& observation) {
    print_transaction_status_fields(id, observation);
    std::cout << "}\n";
}

void print_payment_status(const Hash& id, const PaymentObservation& observation) {
    print_transaction_status_fields(id, observation.transaction);
    std::cout << ",\"inputs\":";
    constexpr std::array states{"null", "\"present\"", "\"missing\"", "\"reserved\""};
    std::cout << states.at(observation.inputs ? static_cast<std::size_t>(*observation.inputs) : 0) << "}\n";
}

void print_payment(const PaymentRequest& request, std::uint32_t network,
                   std::optional<Amount> rate_per_kb = std::nullopt,
                   std::optional<std::uint32_t> change_index = std::nullopt,
                   const EconomicalPaymentPolicy* policy = nullptr,
                   const FeeBumpTerms* bump = nullptr) {
    const auto checked = inspect_payment_request(request, network);
    std::optional<FeeQuote> quote;
    std::optional<EconomicalPaymentInspection> economical;
    if (policy) {
        economical = inspect_economical_payment(request, *policy, network);
        quote = economical->terms.quote;
        rate_per_kb = policy->rate_per_kb;
    } else if (rate_per_kb) {
        quote = quote_fee(request.transaction.inputs.size(), request.transaction.outputs.size(), *rate_per_kb);
        if (checked.intent.fee != quote->fee) throw Error("payment fee differs from requested rate quote");
    }
    const auto& intent = checked.intent;
    const auto display_address = [network](const Hash& owner) {
        return address(owner, network, network == REGTEST_NETWORK ? AddressFormat::legacy : AddressFormat::bech32m);
    };
    std::cout << "{\"network\":\"" << test_network_name(network) << "\",\"txid\":\"" << hex(checked.txid)
              << "\",\"request_version\":" << static_cast<std::uint32_t>(request.mode) << ",\"owner\":";
    if (request.mode == PaymentRequestMode::single_owner) std::cout << '"' << display_address(intent.owner) << '"';
    else std::cout << "null";
    std::cout << ",\"recipient\":\"" << display_address(intent.recipient)
              << "\",\"amount\":\"" << format_amount(intent.amount)
              << "\",\"fee\":\"" << format_amount(intent.fee)
              << "\",\"change\":\"" << format_amount(checked.change)
              << "\",\"change_owner\":";
    if (request.transaction.outputs.size() == 2) std::cout << '"' << display_address(request.transaction.outputs[1].owner) << '"';
    else std::cout << "null";
    if (quote) std::cout << ",\"rate_per_kb\":" << *rate_per_kb << ",\"framed_bytes\":" << quote->bytes;
    if (bump) {
        std::cout << ",\"original_txid\":\"" << hex(bump->original.txid)
                  << "\",\"original_fee\":\"" << format_amount(bump->original.fee)
                  << "\",\"framed_bytes\":" << bump->framed_bytes;
    }
    if (economical) {
        const auto& costs = economical->costs;
        std::cout << ",\"future_rate_per_kb\":" << policy->future_rate_per_kb
                  << ",\"quoted_fee\":\"" << format_amount(quote->fee)
                  << "\",\"excess_fee\":\"" << format_amount(economical->terms.excess_fee)
                  << "\",\"max_fee\":\"" << format_amount(policy->max_fee)
                  << "\",\"max_no_change_excess\":\"" << format_amount(policy->max_no_change_excess)
                  << "\",\"dust_threshold\":\"" << format_amount(costs.dust_threshold)
                  << "\",\"minimum_change\":\"" << format_amount(costs.minimum_change)
                  << "\",\"input_cost\":\"" << format_amount(costs.input_cost)
                  << "\",\"future_input_cost\":\"" << format_amount(costs.future_input_cost)
                  << "\",\"max_inputs\":" << policy->max_inputs
                  << ",\"consolidate\":" << (policy->consolidate ? "true" : "false");
    }
    if (change_index) std::cout << ",\"change_index\":" << *change_index;
    std::cout << ",\"input_total\":\"" << format_amount(checked.input_total)
              << "\",\"chain_status\":\"unverified\",\"inputs\":[";
    for (std::size_t i = 0; i < request.transaction.inputs.size(); ++i) {
        if (i != 0) std::cout << ',';
        const auto& point = request.transaction.inputs[i].previous;
        std::cout << "{\"txid\":\"" << hex(point.txid) << "\",\"index\":" << point.index
                  << ",\"amount\":\"" << format_amount(checked.prevouts[i].amount)
                  << "\",\"owner\":\"" << display_address(checked.prevouts[i].owner) << "\"}";
    }
    std::cout << "]}\n";
}

Transaction read_reviewed_transaction(const std::filesystem::path& path, const std::optional<Hash>& expected) {
    auto tx = decode_transaction(read_file(path, MAX_TX_BYTES));
    if (expected && transaction_id(tx) != *expected)
        throw Error("signed transaction does not match the reviewed transaction ID");
    return tx;
}

WalletPurpose wallet_purpose(std::string_view value) {
    if (value == "receive") return WalletPurpose::receive;
    if (value == "change") return WalletPurpose::change;
    throw Error("wallet purpose must be receive or change");
}

std::uint32_t hd_index(std::string_view value) {
    const auto index = integer(value);
    if (index > MAX_HD_WALLET_COUNT) throw Error("deterministic wallet index exceeds limit");
    return static_cast<std::uint32_t>(index);
}

std::filesystem::path hd_path(const char* value) {
    std::filesystem::path path(value);
    if (path.empty() || path.filename().empty() || path.filename() == "." || path.filename() == "..")
        throw Error("wallet argument must name a file");
    return path;
}

std::string hd_address(const HdWalletAddress& value, std::uint32_t network = REGTEST_NETWORK) {
    return address(value.owner, network, AddressFormat::bech32m);
}

void print_hd_address(const HdWalletAddress& value, std::uint32_t network = REGTEST_NETWORK) {
    std::cout << "{\"purpose\":\"" << (value.purpose == WalletPurpose::receive ? "receive" : "change")
              << "\",\"index\":" << value.index << ",\"address\":\"" << hd_address(value, network) << "\"}";
}

void print_hd_counts(HdWalletState state) {
    std::cout << "{\"receive_count\":" << state.receive_count << ",\"change_count\":" << state.change_count << "}";
}

void print_hd_state(HdWalletState state, std::uint32_t network = REGTEST_NETWORK) {
    if (network == REGTEST_NETWORK) print_hd_counts(state);
    else std::cout << "{\"network\":\"" << test_network_name(network) << "\",\"receive_count\":"
                   << state.receive_count << ",\"change_count\":" << state.change_count
                   << ",\"issuance_suspended\":" << (state.issuance_suspended ? "true" : "false") << "}";
    std::cout << '\n';
}

/** Read one bounded address line, including a final line without a newline.
 * A long, empty or malformed record fails the entire preparation. */
std::optional<Hash> read_public_owner(std::istream& input, std::uint32_t network) {
    std::array<char, 160> line{};
    if (!input.getline(line.data(), static_cast<std::streamsize>(line.size()))) {
        if (input.eof() && !input.bad() && input.gcount() == 0) return std::nullopt;
        throw Error("cannot read bounded public owner line");
    }
    auto length = static_cast<std::size_t>(input.gcount());
    if (!input.eof()) --length; // getline counts the extracted delimiter.
    if (length != 0 && line[length - 1] == '\r') --length;
    return parse_address(std::string(line.data(), length), network);
}

/** Print a stream of page records and a separate successful completion record.
 * Callers must discard incomplete output if the process fails. */
template <class Scan>
void print_hd_recovery(HdWalletState bounds, std::uint32_t network, Scan scan) {
    std::uint64_t scanned = 0;
    const auto total = static_cast<std::uint64_t>(bounds.receive_count) + bounds.change_count;
    const auto visit = [&](const HdRecoveryPage& page) {
            const auto& first = page.addresses.front().address;
            scanned += page.addresses.size();
            std::cout << "{\"type\":\"page\",\"tip\":\"" << hex(page.tip)
                      << "\",\"tip_height\":" << page.tip_height
                      << ",\"purpose\":\"" << (first.purpose == WalletPurpose::receive ? "receive" : "change")
                      << "\",\"start\":" << first.index << ",\"count\":" << page.addresses.size()
                      << ",\"scanned_so_far\":" << scanned << ",\"total_requested\":" << total << ",\"matches\":[";
            bool separator = false;
            for (const auto& entry : page.addresses) {
                if (!entry.first_received_height) continue;
                if (separator) std::cout << ',';
                separator = true;
                std::cout << "{\"owner\":";
                print_hd_address(entry.address, network);
                std::cout << ",\"first_received_height\":" << *entry.first_received_height
                          << ",\"confirmed\":\"" << format_amount(entry.confirmed)
                          << "\",\"mature_next_block\":\"" << format_amount(entry.mature_next_block) << "\"}";
            }
            std::cout << "]}" << std::endl;
            if (!std::cout) throw Error("cannot write recovery scan progress");
        };
    const auto report = scan(visit);
    std::cout << "{\"type\":\"summary\",\"tip\":\"" << hex(report.tip)
              << "\",\"tip_height\":" << report.tip_height << ",\"issued_at_start\":";
    print_hd_counts(report.issued_at_start);
    std::cout << ",\"scanned\":";
    print_hd_counts(report.scanned);
    std::cout << ",\"observed\":";
    print_hd_counts(report.observed);
    if (supports_wallet_issuance_suspension(network))
        std::cout << ",\"network\":\"" << test_network_name(network) << "\",\"issuance_suspended\":"
                  << (report.issued_at_start.issuance_suspended ? "true" : "false");
    std::cout << ",\"coverage\":\"confirmed_selected_chain_within_ranges\",\"issuance_complete\":false,"
                 "\"counters_advanced\":false}" << std::endl;
    if (!std::cout) throw Error("cannot write recovery scan summary");
}

void print_fee_observation(const FeeObservation& sample) {
    const auto status = sample.status == FeeObservationStatus::no_data ? "no_data" :
        sample.status == FeeObservationStatus::low_sample ? "low_sample" : "observed";
    std::cout << "{\"tip\":\"" << hex(sample.tip) << "\",\"tip_height\":" << sample.tip_height
              << ",\"scanned_blocks\":" << sample.scanned_blocks << ",\"sample_blocks\":" << sample.sample_blocks
              << ",\"transactions\":" << sample.transactions << ",\"total_fee_units\":" << sample.total_fee
              << ",\"total_bytes\":" << sample.total_bytes << ",\"status\":\"" << status
              << "\",\"rate_per_kb\":";
    if (sample.rate_per_kb) std::cout << *sample.rate_per_kb;
    else std::cout << "null";
    std::cout << "}\n";
}

void print_confirmation_fee_estimate(const ConfirmationFeeEstimate& sample) {
    constexpr std::array status{"insufficient_samples", "unknown_pending", "unavailable", "estimated"};
    std::cout << "{\"tip\":\"" << hex(sample.tip) << "\",\"tip_height\":" << sample.tip_height
              << ",\"target\":" << sample.target << ",\"history_start_height\":" << sample.history_start_height
              << ",\"observations\":" << sample.observations << ",\"successes\":" << sample.successes
              << ",\"removed\":" << sample.removed << ",\"immature\":" << sample.immature
              << ",\"unknown_pending\":" << sample.unknown_pending
              << ",\"sample_count\":" << sample.sample_count << ",\"sample_successes\":" << sample.sample_successes
              << ",\"sample_admission_blocks\":" << sample.sample_admission_blocks
              << ",\"sample_confirmation_blocks\":" << sample.sample_confirmation_blocks
              << ",\"tail_count\":" << sample.tail_count << ",\"tail_successes\":" << sample.tail_successes
              << ",\"status\":\"" << status.at(static_cast<std::size_t>(sample.status))
              << "\",\"rate_per_kb\":";
    if (sample.rate_per_kb) std::cout << *sample.rate_per_kb;
    else std::cout << "null";
    std::cout << "}\n";
}

volatile sig_atomic_t rpc_stop = 0;
void rpc_stop_handler(int) { rpc_stop = 1; }

/** The standalone CLI installs handlers before opening the node, then checks
 * the stop flag between serial calls. An active call is not interrupted.
 */
void run_local_rpc(const std::filesystem::path& directory, const ConsensusParams& params) {
    rpc_stop = 0;
    struct sigaction action{}, old_int{}, old_term{};
    action.sa_handler = rpc_stop_handler;
    if (::sigemptyset(&action.sa_mask) != 0 || ::sigaction(SIGINT, &action, &old_int) != 0)
        throw Error("Cannot install local RPC SIGINT handler");
    if (::sigaction(SIGTERM, &action, &old_term) != 0) {
        (void)::sigaction(SIGINT, &old_int, nullptr);
        throw Error("Cannot install local RPC SIGTERM handler");
    }
    struct Restore {
        struct sigaction& old_int;
        struct sigaction& old_term;
        ~Restore() {
            (void)::sigaction(SIGINT, &old_int, nullptr);
            (void)::sigaction(SIGTERM, &old_term, nullptr);
        }
    } restore{old_int, old_term};
    LocalRpcServer server(directory, params);
    while (!rpc_stop) server.serve_one();
}
}

int main(int argc, char** argv) {
    try {
        using namespace cupid;
        int index = 1;
        std::filesystem::path directory;
        ConsensusParams params;
        bool selected_network = false;
        bool plaintext = false;
        int passphrase_fd = -1;
        std::optional<RestartAnchor> restart_anchor;
        std::optional<VerifiedMetadataRestart> verified_restart;
        std::filesystem::path restart_descriptor_file;
        auto body_policy = OmittedBodyPolicy::require_all;
        bool disk_selected = false;
        bool indexed_metadata = false;
        while (index < argc) {
            const std::string_view option = argv[index];
            if (option == "--network") {
                if (selected_network || ++index >= argc) throw Error("--network needs one test profile");
                selected_network = true;
                const auto profile = test_network_params(argv[index++]);
                if (!profile) throw Error("unsupported network; choose regtest, private-test or testnet-v1");
                params = *profile;
            } else if (option == "--datadir") {
                if (!directory.empty() || ++index >= argc) throw Error("--datadir needs one directory");
                directory = argv[index++];
                if (directory.empty()) throw Error("--datadir cannot be empty");
            } else if (option == "--plaintext-regtest") {
                if (plaintext) throw Error("Duplicate --plaintext-regtest");
                plaintext = true;
                ++index;
            } else if (option == "--disk-selected-state") {
                if (disk_selected) throw Error("duplicate --disk-selected-state");
                disk_selected = true;
                ++index;
            } else if (option == "--indexed-chain-metadata") {
                if (indexed_metadata) throw Error("duplicate --indexed-chain-metadata");
                indexed_metadata = true;
                ++index;
            } else if (option == "--allow-omitted-bodies") {
                if (body_policy == OmittedBodyPolicy::allow_anchored) throw Error("duplicate --allow-omitted-bodies");
                body_policy = OmittedBodyPolicy::allow_anchored;
                ++index;
            } else if (option == "--restart-anchor") {
                if (restart_anchor || ++index >= argc) throw Error("--restart-anchor needs BLOCKS:DIGEST");
                restart_anchor = parse_restart_anchor(argv[index++]);
            } else if (option == "--verified-metadata-restart") {
                if (verified_restart || argc - index < 6)
                    throw Error("--verified-metadata-restart needs ARTIFACT DESCRIPTOR DIGEST MAX_NODES MAX_BYTES");
                ++index;
                verified_restart.emplace();
                verified_restart->artifact = argv[index++];
                restart_descriptor_file = argv[index++];
                verified_restart->retained_digest = hash_from_hex(argv[index++]);
                verified_restart->max_nodes = integer(argv[index++]);
                verified_restart->max_file_bytes = integer(argv[index++]);
            } else if (option == "--passphrase-fd") {
                if (passphrase_fd >= 0 || ++index >= argc) throw Error("--passphrase-fd needs one descriptor");
                const auto fd = integer(argv[index++]);
                if (fd > static_cast<std::uint64_t>(std::numeric_limits<int>::max()))
                    throw Error("Invalid passphrase descriptor");
                passphrase_fd = static_cast<int>(fd);
            } else if (option.starts_with("--") && option != "--help" && option != "--version") {
                throw Error("unknown network option; use --help");
            } else break;
        }
        if (plaintext && passphrase_fd >= 0) throw Error("Plaintext fixtures do not use a passphrase");
        if (index == argc || std::string_view(argv[index]) == "--help") {
            usage(); return 0;
        }
        const std::string command = argv[index++];
        if (command == "export-metadata-restart") {
            if (argc-index != 4 || restart_anchor || verified_restart ||
                body_policy != OmittedBodyPolicy::require_all || plaintext || passphrase_fd >= 0)
                throw Error("export-metadata-restart requires four arguments and ordinary unanchored validation");
            const auto max_nodes = integer(argv[index+2]);
            const auto max_bytes = integer(argv[index+3]);
            require_crypto();
            if (directory.empty()) directory = default_directory(params.network);
            std::cout << hex(export_verified_restart(directory, params, argv[index], argv[index+1],
                                                     max_nodes, max_bytes)) << '\n';
            return 0;
        }
        if (body_policy == OmittedBodyPolicy::allow_anchored && !restart_anchor)
            throw Error("--allow-omitted-bodies requires --restart-anchor");
        if (verified_restart && (!disk_selected || !indexed_metadata || restart_anchor ||
                                 body_policy != OmittedBodyPolicy::require_all))
            throw Error("--verified-metadata-restart requires indexed disk-selected state without a restart anchor");
        const bool wallet_query = command == "history" || command == "history-indexed" ||
            command == "pending-history" || command == "transaction-status" || command == "payment-status" ||
            command == "prepare-pending-fee-bump" ||
            is_watch_command(command) ||
            command == "fee-observe" ||
            command == "hd-recovery-scan" || command == "hd-recovery-scan-indexed";
        if (restart_anchor && !wallet_query && command != "run" && command != "serve" && command != "sync" &&
            command != "info" && command != "verify" && command != "restart-anchor" && command != "mine" &&
            command != "balance" && command != "export-block" && command != "import-block" &&
            command != "omit-undo" && command != "collect-branch-garbage")
            throw Error("command does not support a local restart anchor");
        if (disk_selected && !wallet_query && command != "run" && command != "serve" && command != "sync" &&
            command != "info" && command != "verify" && command != "restart-anchor" && command != "mine" &&
            command != "balance" && command != "export-block" && command != "import-block" &&
            command != "collect-branch-garbage")
            throw Error("command does not support experimental disk-selected state");
        if (indexed_metadata && !wallet_query && command != "run" && command != "serve" && command != "sync" &&
            command != "info" && command != "verify" && command != "restart-anchor" && command != "mine" &&
            command != "balance" && command != "export-block" && command != "import-block" &&
            command != "collect-branch-garbage")
            throw Error("command does not support experimental indexed chain metadata");
        const auto startup_mode = indexed_metadata ? ChainstateMode::indexed_metadata : ChainstateMode::normal;
        const auto open_query_node = [&] {
            return Node(directory, params, startup_mode, {}, unix_time, restart_anchor, disk_selected,
                        body_policy, verified_restart);
        };
        if (command == "--version") {
            std::cout << "CupidCoin Core 0.1.0\n" << crypto_version()
                      << "\nSQLite " << sqlite3_libversion() << '\n'; return 0;
        }
        require_crypto();
        auto need = [&](int minimum, int maximum) {
            if (argc-index < minimum || argc-index > maximum)
                throw Error("wrong argument count; use --help");
        };
        // Reject malformed indexed opens before taking ownership of the store.
        // Network commands validate their endpoints and options at their own opens.
        std::optional<std::uint64_t> branch_gc_limit;
        if (command == "collect-branch-garbage") {
            need(0,1);
            if (index < argc) {
                branch_gc_limit = integer(argv[index]);
                if (*branch_gc_limit == 0 || *branch_gc_limit > MAX_BRANCH_GC_REMOVALS)
                    throw Error("branch collection deletion limit must be in 1..100000");
            }
        }
        if (indexed_metadata) {
            if (command == "info" || command == "verify" || command == "restart-anchor") need(0,0);
            else if (command == "mine") {
                need(1,2);
                const auto count = integer(argv[index]);
                if (count == 0 || count > 10'000) throw Error("mine count must be in 1..10000");
                if (argc-index == 2) (void)parse_address(argv[index+1], params.network);
            } else if (command == "balance") {
                need(0,1);
                if (index < argc) (void)parse_address(argv[index], params.network);
            } else if (command == "export-block") {
                need(2,2);
                (void)hash_from_hex(argv[index]);
            } else if (command == "import-block") need(1,1);
        }
        if (verified_restart) {
            if (directory.empty()) directory = default_directory(params.network);
            verified_restart = read_verified_restart_option(directory, params, verified_restart->artifact,
                restart_descriptor_file, verified_restart->retained_digest, verified_restart->max_nodes,
                verified_restart->max_file_bytes);
        }
        if (command == "mining-work") {
            need(2,7);
            if (plaintext || passphrase_fd >= 0) throw Error("Mining work does not accept wallet secrets");
            const std::string_view operation = argv[index];
            if (directory.empty() && (operation == "fetch" || operation == "fetch-template" ||
                                      operation == "allocate" || operation == "submit" || operation == "submit-range"))
                directory = default_directory(params.network);
            std::vector<std::string_view> args;
            for (int i = index; i < argc; ++i) args.emplace_back(argv[i]);
            run_mining_work(directory, params, args, std::cout);
            return 0;
        }
        if (command == "resolve-seed") {
            need(1,1);
            if (plaintext || passphrase_fd >= 0) throw Error("DNS bootstrap does not accept wallet options");
            for (const auto& endpoint : transport::resolve_dns_seed(params.network, argv[index]))
                std::cout << endpoint.to_string() << '\n';
            return 0;
        }
        // The legacy single-key wallet stays confined to regtest.
        if (params.network != REGTEST_NETWORK) {
            const bool deterministic_wallet = command == "hd-init" || command == "hd-state" ||
                command == "hd-rotate-passphrase" ||
                command == "hd-submission" || command == "hd-export-submission" || command == "hd-abandon-submission" ||
                command == "hd-address" || command == "hd-owners" || command == "hd-recovery-owners" ||
                command == "hd-recovery-scan" || command == "hd-recovery-scan-indexed" ||
                command == "hd-recovery-scan-rpc" ||
                command == "hd-advance-recovery" ||
                command == "hd-resume-issuance" || command == "hd-backup" || command == "hd-restore" ||
                command == "hd-sign-payment" || command == "hd-send" || command == "hd-replace-pending" ||
                command == "hd-create-payment" ||
                command == "hd-prepare-vault-rate" || command == "hd-prepare-vault-policy";
            if (plaintext || (passphrase_fd >= 0 && !deterministic_wallet))
                throw Error("wallet options require a deterministic vault command on the selected network");
            if (command == "mine") {
                need(2,2);
                (void)parse_address(argv[index+1], params.network);
            } else if (command == "balance") {
                need(1,1);
                (void)parse_address(argv[index], params.network);
            } else if (command != "owner-address" && command != "info" &&
                       command != "chain-anchors" &&
                       command != "verify" && command != "reindex" && command != "enable-branch-state" &&
                       command != "enable-block-metadata" && command != "separate-block-bodies" &&
                       command != "enable-undo-omissions" && command != "omit-undo" &&
                       command != "restart-anchor" && command != "collect-branch-garbage" &&
                       command != "run" && command != "serve" && command != "sync" && command != "mine-worker" &&
                       command != "relay" && command != "submit" && command != "replace-pending" &&
                       command != "export-block" && command != "import-block" &&
                       command != "history" && command != "history-indexed" && command != "pending-history" &&
                       command != "transaction-status" && command != "payment-status" &&
                       command != "fee-observe" && command != "fee-quote" && command != "fee-estimate" &&
                       command != "hd-prepare-payment" && command != "hd-prepare-payment-rate" &&
                       command != "hd-prepare-payment-policy" && command != "inspect-payment-policy" &&
                       command != "wallet-fee-costs" && command != "inspect-payment" &&
                       command != "prepare-fee-bump" && command != "prepare-pending-fee-bump" &&
                       !deterministic_wallet && !is_watch_command(command) && !command.starts_with("rpc-")) {
                throw Error("command is not supported on " + std::string(test_network_name(params.network)));
            }
        }
        if (command == "omit-undo") {
            need(1, argc);
            if (!restart_anchor) throw Error("omit-undo requires --restart-anchor");
            if (body_policy != OmittedBodyPolicy::require_all)
                throw Error("omit-undo requires retained block bodies");
            if (plaintext || passphrase_fd >= 0) throw Error("omit-undo does not use wallet options");
            std::vector<Hash> blocks;
            blocks.reserve(static_cast<std::size_t>(argc - index));
            while (index < argc) blocks.push_back(hash_from_hex(argv[index++]));
            if (directory.empty()) directory = default_directory(params.network);
            const auto omitted = Chainstate::omit_undo(directory, params, *restart_anchor, blocks);
            std::cout << "{\"omitted_undo\":" << omitted << "}\n";
            return 0;
        }
        if (command == "owner-address") {
            need(1,1);
            std::cout << address(hash_from_hex(argv[index]), params.network, AddressFormat::bech32m) << '\n';
            return 0;
        }
        if (command == "prepare-pending-fee-bump" || command == "rpc-prepare-pending-fee-bump") {
            need(6,7);
            if (plaintext || passphrase_fd >= 0) throw Error("Fee bump preparation does not accept wallet options");
            const auto id = hash_from_hex(argv[index]);
            const auto change = parse_address(argv[index+1], params.network);
            const auto recipient = parse_address(argv[index+2], params.network);
            const auto amount = parse_amount(argv[index+3]);
            const auto fee = parse_amount(argv[index+4]);
            const bool single_owner = argc-index == 7;
            if (single_owner && (params.network != REGTEST_NETWORK ||
                                std::string_view(argv[index+6]) != "--single-owner"))
                throw Error("Only regtest supports the --single-owner fee bump option");
            if (is_zero(id) || change == recipient || amount == 0 || fee == 0)
                throw Error("Fee bump requires a transaction ID, distinct payment and change, and positive amounts");

            if (directory.empty()) directory = default_directory(params.network);
            auto request = command == "rpc-prepare-pending-fee-bump"
                ? LocalRpcClient(directory, params).pending_payment_request(id)
                : open_query_node().pending_payment_request(id);
            const auto& outputs = request.transaction.outputs;
            if (outputs.size() != 2 || outputs[0].owner != recipient || outputs[0].amount != amount ||
                outputs[1].owner != change)
                throw Error("Pending payment differs from the reviewed recipient, amount or change");
            if (single_owner) request.mode = PaymentRequestMode::single_owner;
            const auto bump = prepare_fee_bump(request, id, fee, params.network);
            write_file_new(argv[index+5], encode_payment_request(request, params.network));
            print_payment(request, params.network, std::nullopt, std::nullopt, nullptr, &bump);
            return 0;
        }
        if (command.starts_with("rpc-")) {
            if (plaintext || passphrase_fd >= 0) throw Error("Local RPC does not accept wallet secrets");
            if (directory.empty()) directory = default_directory(params.network);
            const LocalRpcClient client(directory, params);
            if (command == "rpc-serve") {
                need(0,0);
                run_local_rpc(directory, params);
            } else if (command == "rpc-info") {
                need(0,0);
                const auto info = client.info();
                std::cout << "{\"tip\":\"" << hex(info.tip) << "\",\"tip_height\":" << info.tip_height
                          << ",\"pending_count\":" << info.pending_count << "}\n";
            } else if (command == "rpc-collect-private-indexes") {
                need(0,1);
                const auto seconds = index < argc ? integer(argv[index]) : 300;
                if (seconds == 0 || seconds > 300) throw Error("collection wait must be in 1..300 seconds");
                const auto report = client.collect_private_indexes(
                    std::chrono::milliseconds{static_cast<std::int64_t>(seconds * 1000)});
                const auto print = [](const std::optional<IndexCollectionReport>& value) {
                    if (!value) { std::cout << "null"; return; }
                    std::cout << "{\"roots_verified\":" << value->roots_verified
                              << ",\"nodes_retained\":" << value->nodes_retained
                              << ",\"nodes_removed\":" << value->nodes_removed
                              << ",\"file_bytes_before\":" << value->file_bytes_before
                              << ",\"file_bytes_after\":" << value->file_bytes_after
                              << ",\"reusable_bytes_before\":" << value->reusable_bytes_before
                              << ",\"reusable_bytes_after\":" << value->reusable_bytes_after << '}';
                };
                std::cout << "{\"owner\":"; print(report.owner);
                std::cout << ",\"metadata\":"; print(report.metadata);
                std::cout << "}\n";
            } else if (command == "rpc-transaction-status") {
                need(1,1);
                const auto id = hash_from_hex(argv[index]);
                print_transaction_status(id, client.transaction_status(id));
            } else if (command == "rpc-payment-status") {
                need(2,2);
                const auto id = hash_from_hex(argv[index+1]);
                const auto tx = read_reviewed_transaction(argv[index], id);
                print_payment_status(id, client.payment_status(tx));
            } else if (command == "rpc-submit") {
                need(2,2);
                const auto expected = hash_from_hex(argv[index+1]);
                const auto tx = read_reviewed_transaction(argv[index], expected);
                std::cout << hex(client.submit(tx, expected)) << '\n';
            } else if (command == "rpc-replace-pending") {
                need(4,4);
                const auto old_id = hash_from_hex(argv[index+1]);
                const auto expected = hash_from_hex(argv[index+2]);
                const auto tx = read_reviewed_transaction(argv[index], expected);
                const auto fee = parse_amount(argv[index+3]);
                std::cout << hex(client.replace_pending(old_id, tx, expected, fee)) << '\n';
            } else if (command == "rpc-prepare-payment") {
                need(5,5);
                if (params.network != REGTEST_NETWORK) throw Error("Single-owner payment preparation is regtest only");
                const auto owner = parse_address(argv[index], REGTEST_NETWORK);
                const auto recipient = parse_address(argv[index+1], REGTEST_NETWORK);
                const auto request = client.prepare_payment(owner, recipient, parse_amount(argv[index+2]),
                                                            parse_amount(argv[index+3]));
                write_file_new(argv[index+4], encode_payment_request(request));
                std::cout << hex(transaction_id(request.transaction)) << '\n';
            } else if (command == "rpc-hd-prepare-payment") {
                need(6, static_cast<int>(MAX_WATCH_OWNERS + 5));
                const auto change = parse_address(argv[index], params.network);
                const auto recipient = parse_address(argv[index+1], params.network);
                const auto amount = parse_amount(argv[index+2]);
                const auto fee = parse_amount(argv[index+3]);
                const auto destination = hd_path(argv[index+4]);
                std::vector<Hash> owners;
                for (int i = index + 5; i < argc; ++i)
                    owners.push_back(parse_address(argv[i], params.network));
                const WatchOwners set(owners);
                if (!set.contains(change) || amount == 0 || fee > MAX_MONEY - amount || is_zero(recipient))
                    throw Error("invalid payment intent or change owner");
                if (wallet_exists(destination)) throw Error("payment request destination already exists");
                const auto request = client.prepare_payment(set, change, recipient, amount, fee);
                write_file_new(destination, encode_payment_request(request, params.network));
                std::cout << hex(transaction_id(request.transaction)) << '\n';
            } else if (command == "rpc-hd-prepare-batches" || command == "rpc-hd-prepare-batches-rate" ||
                       command == "rpc-hd-prepare-batches-policy") {
                const bool economical = command == "rpc-hd-prepare-batches-policy";
                const bool rate_based = command != "rpc-hd-prepare-batches";
                const int extra = economical ? 5 : 0;
                need(7 + extra, static_cast<int>(MAX_LOCAL_RPC_PAYMENT_OWNERS + 6) + extra);
                const auto tip = hash_from_hex(argv[index]);
                const auto change = parse_address(argv[index+1], params.network);
                const auto recipient = parse_address(argv[index+2], params.network);
                const auto amount = parse_amount(argv[index+3]);
                const auto fee_or_rate = rate_based ? integer(argv[index+4]) : parse_amount(argv[index+4]);
                const auto policy = economical ? std::optional(payment_policy(argv + index + 4)) : std::nullopt;
                const auto destination = hd_path(argv[index+5+extra]);
                if (wallet_exists(destination)) throw Error("payment request destination already exists");
                std::vector<Hash> owners;
                if (std::string_view(argv[index+6+extra]) == "--owners-file") {
                    need(8 + extra,8 + extra);
                    std::ifstream input(hd_path(argv[index+7+extra]), std::ios::binary);
                    if (!input) throw Error("cannot open public owner file");
                    while (const auto owner = read_public_owner(input, params.network)) {
                        if (owners.size() == MAX_LOCAL_RPC_PAYMENT_OWNERS)
                            throw Error("Local RPC payment manifest owner count exceeds limit");
                        owners.push_back(*owner);
                    }
                } else {
                    for (int i = index+6+extra; i < argc; ++i)
                        owners.push_back(parse_address(argv[i], params.network));
                }
                const auto request = policy
                    ? client.prepare_payment_batches_economical(owners, tip, change, recipient, amount, *policy)
                    : rate_based
                    ? client.prepare_payment_batches_at_rate(owners, tip, change, recipient, amount, fee_or_rate)
                    : client.prepare_payment_batches(owners, tip, change, recipient, amount, fee_or_rate);
                write_file_new(destination, encode_payment_request(request, params.network));
                if (rate_based) print_payment(request, params.network, fee_or_rate, std::nullopt, policy ? &*policy : nullptr);
                else std::cout << hex(transaction_id(request.transaction)) << '\n';
            } else if (command == "rpc-fee-observe") {
                need(0,2);
                const auto count = argc-index >= 1 ? integer(argv[index]) : MAX_FEE_OBSERVATION_BLOCKS;
                const auto tip = argc-index == 2 ? std::optional<Hash>(hash_from_hex(argv[index+1])) : std::nullopt;
                print_fee_observation(client.fee_observe(count, tip));
            } else if (command == "rpc-fee-estimate") {
                need(1,2);
                const auto target = integer(argv[index]);
                const auto tip = argc-index == 2 ? std::optional<Hash>(hash_from_hex(argv[index+1])) : std::nullopt;
                print_confirmation_fee_estimate(client.fee_estimate(target, tip));
            } else if (is_watch_command(std::string_view(command).substr(4))) {
                if (static_cast<std::size_t>(argc-index) > MAX_WATCH_OWNERS +
                    (command == "rpc-watch-utxos-economical" ? 5 : 3))
                    throw Error("too many watch command arguments");
                std::vector<std::string_view> args;
                for (int i = index; i < argc; ++i) args.emplace_back(argv[i]);
                run_watch_command(directory, std::string_view(command).substr(4), args, std::cout, true, params);
            } else {
                throw Error("unknown local RPC command; use --help");
            }
            return 0;
        }
        if (command == "relay") {
            need(2,3);
            const auto endpoint = endpoint_argument(argv[index]);
            endpoint.require_peer();
            const auto expected = argc-index == 3 ? std::optional<Hash>(hash_from_hex(argv[index+2])) : std::nullopt;
            const auto tx = read_reviewed_transaction(argv[index+1], expected);
            std::cout << hex(relay_transaction(tx, endpoint, params)) << '\n';
            return 0;
        }
        if (command == "mine-worker") {
            need(1,1);
            if (plaintext || passphrase_fd >= 0) throw Error("Mining worker does not accept wallet secrets");
            if (directory.empty()) directory = default_directory(params.network);
            run_mining_worker(directory, params, integer(argv[index]));
            return 0;
        }
        if (command == "run") {
            bool remember_peers = false;
            auto options = run_options(argc, argv, index, remember_peers, params.network);
            if (directory.empty()) directory = default_directory(params.network);
            // Inspect reporting descriptors before the wake pipe can reuse an
            // already-closed stdout/stderr number.
            RunOutput output(STDOUT_FILENO);
            RunOutput errors(STDERR_FILENO);
            RunControl control;
            const RunSignals signals(control);
            // Node is destroyed before signal restoration, and the wake pipe
            // outlives both. A stop during startup stays pending for run_peers.
            try {
                if ((restart_anchor || disk_selected || indexed_metadata) &&
                    (!std::filesystem::is_regular_file(directory / "chainstate.required") ||
                     !std::filesystem::is_regular_file(directory / "chainstate.sqlite")))
                    throw Error("authenticated startup options require an existing chainstate directory");
                const bool private_directory = options.local_rpc || options.mining_owner;
                if (private_directory && !indexed_metadata) directory = prepare_local_rpc_directory(directory);
                Node node(directory, params, startup_mode, {}, unix_time, restart_anchor, disk_selected,
                          body_policy, verified_restart);
                // An unsupported schema must fail before narrowing its permissions.
                if (private_directory && indexed_metadata) directory = prepare_local_rpc_directory(directory);
                std::optional<PeerCache> cache;
                if (remember_peers) {
                    cache.emplace(node.directory() / "peers.dat", node.chain().params().network,
                                  node.chain().genesis_id());
                    cache->append_to(options.connect);
                    validate_run_options(options);
                }
                RunCallbacks callbacks;
                callbacks.discovery_cache_error = [&](std::string_view error) {
                    report_run_error(errors, "cupidcoin: learned peer cache: ", error);
                };
                callbacks.ready = [&, listeners = options.listen.size(), peers = options.connect.size()] {
                    std::ostringstream record;
                    record.exceptions(std::ios::badbit | std::ios::failbit);
                    record << "Running " << test_network_name(params.network) << " peer service with " << listeners
                           << " listener(s) and " << peers << " configured peer(s)\n";
                    output.emit(record.str());
                };
                callbacks.sync_finished = [&](PeerSyncOutcome outcome) {
                    const auto endpoint = outcome.endpoint.to_string();
                    if (const auto* result = std::get_if<SyncResult>(&outcome.outcome)) {
                        if (cache && !outcome.learned && !outcome.sync_only && result->stop == SyncStop::complete)
                            cache->remember(outcome.endpoint);
                        std::ostringstream record;
                        record.exceptions(std::ios::badbit | std::ios::failbit);
                        record << "{\"peer\":\"" << endpoint << "\",\"new_blocks\":" << result->new_blocks
                               << ",\"stop\":\"" << sync_stop_name(result->stop)
                               << "\",\"charged_bytes\":" << result->charged_bytes << "}\n";
                        output.emit(record.str());
                    } else {
                        const auto failure = std::get<std::exception_ptr>(outcome.outcome);
                        if (!failure) throw Error("peer failure did not contain an exception");
                        try { std::rethrow_exception(failure); }
                        catch (const std::exception& error) {
                            report_run_error(errors, "cupidcoin: peer " + endpoint + ": ", error.what());
                        }
                    }
                };
                run_peers(node, std::move(options), control, std::move(callbacks));
                std::ostringstream record;
                record.exceptions(std::ios::badbit | std::ios::failbit);
                record << "Stopped " << test_network_name(params.network) << " peer service\n";
                print_info(node, record);
                output.emit(record.str());
                return 0;
            } catch (const std::exception& error) {
                report_run_error(errors, "cupidcoin: ", error.what());
                return 1;
            }
        }
        if (command == "serve" || command == "sync") {
            const bool syncing = command == "sync";
            need(1, syncing ? 8 : 1);
            const auto endpoint = endpoint_argument(argv[index]);
            SyncLimits limits;
            if (syncing) {
                endpoint.require_peer();
                limits = sync_limits(argc, argv, index + 1);
                validate_sync_limits(limits);
            }
            // Validate all network arguments before Node can create or recover files.
            if (directory.empty()) directory = default_directory(params.network);
            Node node(directory, params, startup_mode, {}, unix_time, restart_anchor, disk_selected,
                      body_policy, verified_restart);
            if (syncing) {
                const auto result = sync_peer(node, endpoint, limits);
                std::cout << "{\"new_blocks\":" << result.new_blocks << ",\"height\":"
                          << node.chain().tip_header().height << ",\"stop\":\"" << sync_stop_name(result.stop)
                          << "\",\"charged_bytes\":" << result.charged_bytes << "}\n";
            } else {
                std::cout << "Starting " << test_network_name(params.network) << " peer listener at "
                          << endpoint.to_string() << std::endl;
                serve(node, endpoint);
            }
            return 0;
        }
        if (command == "history" || command == "history-indexed") {
            need(3,4);
            const auto owner = parse_address(argv[index], params.network);
            const auto first = integer(argv[index+1]);
            const auto count = integer(argv[index+2]);
            if (first == 0 || count == 0 || count > MAX_HISTORY_BLOCKS)
                throw Error("history requires a positive first height and a count in 1..16");
            const auto tip = argc-index == 4 ? std::optional<Hash>(hash_from_hex(argv[index+3])) : std::nullopt;
            if (directory.empty()) directory = default_directory(params.network);
            const auto node = open_query_node();
            if (command == "history-indexed") {
                if (tip && *tip != node.chain().tip()) throw Error("history tip changed; restart the scan");
                if (first > node.chain().tip_header().height && first - node.chain().tip_header().height != 1)
                    throw Error("history starts beyond the selected tip");
                const WalletHistoryIndex history(node);
                print_history(history.history(WatchOwners(std::span(&owner, 1)), first, count, tip).history);
            } else print_history(confirmed_history(node, owner, first, count, tip));
            return 0;
        }
        if (command == "pending-history") {
            need(1,1);
            const auto owner = parse_address(argv[index], params.network);
            if (directory.empty()) directory = default_directory(params.network);
            const auto node = open_query_node();
            print_pending_history(node.pending_history(owner));
            return 0;
        }
        if (command == "transaction-status") {
            need(1,1);
            const auto id = hash_from_hex(argv[index]);
            if (directory.empty()) directory = default_directory(params.network);
            const auto node = open_query_node();
            print_transaction_status(id, node.transaction_status(id));
            return 0;
        }
        if (command == "payment-status") {
            need(2,2);
            const auto id = hash_from_hex(argv[index+1]);
            const auto tx = read_reviewed_transaction(argv[index], id);
            if (directory.empty()) directory = default_directory(params.network);
            const auto node = open_query_node();
            print_payment_status(id, node.payment_status(tx));
            return 0;
        }
        if (command == "prepare-payment") {
            need(5,5);
            const auto owner = parse_address(argv[index], REGTEST_NETWORK);
            const auto recipient = parse_address(argv[index+1], REGTEST_NETWORK);
            const auto amount = parse_amount(argv[index+2]);
            const auto fee = parse_amount(argv[index+3]);
            if (directory.empty()) directory = default_directory();
            const Node node(directory);
            const auto request = node.prepare_payment(owner, recipient, amount, fee);
            write_file_new(argv[index+4], encode_payment_request(request));
            std::cout << hex(transaction_id(request.transaction)) << '\n';
            return 0;
        }
        if (command == "hd-prepare-payment" || command == "hd-prepare-payment-rate" ||
            command == "hd-prepare-payment-policy") {
            const bool economical = command == "hd-prepare-payment-policy";
            const bool rate_based = command != "hd-prepare-payment";
            const int extra = economical ? 5 : 0;
            need(6 + extra,static_cast<int>(MAX_PAYMENT_OWNER_STREAM + 5) + extra);
            const auto change = parse_address(argv[index], params.network);
            const auto recipient = parse_address(argv[index+1], params.network);
            const auto amount = parse_amount(argv[index+2]);
            const auto fee_or_rate = rate_based ? integer(argv[index+3]) : parse_amount(argv[index+3]);
            const auto policy = economical ? std::optional(payment_policy(argv + index + 3)) : std::nullopt;
            const auto minimum_fee = rate_based ? quote_fee(1, 1, fee_or_rate).fee : fee_or_rate;
            const auto destination = hd_path(argv[index+4+extra]);
            if (amount == 0 || minimum_fee > MAX_MONEY - amount || is_zero(recipient) || is_zero(change))
                throw Error("invalid payment intent or change owner");
            if (wallet_exists(destination)) throw Error("payment request destination already exists");
            int next_owner = index + 5 + extra;
            const bool from_file = std::string_view(argv[next_owner]) == "--owners-file";
            std::ifstream owner_file;
            if (from_file) {
                need(7 + extra,7 + extra);
                owner_file.open(hd_path(argv[next_owner + 1]), std::ios::binary);
                if (!owner_file) throw Error("cannot open public owner file");
            } else {
                // Preserve validation before opening chainstate for positional
                // arguments, including the original small-owner-set behavior.
                bool found_change = false;
                for (int i = next_owner; i < argc; ++i)
                    found_change = (parse_address(argv[i], params.network) == change) || found_change;
                if (!found_change) throw Error("payment change owner is absent from owner stream");
            }
            const auto next_page = [&]() -> std::optional<WatchOwners> {
                std::vector<Hash> owners;
                owners.reserve(MAX_WATCH_OWNERS);
                while (owners.size() < MAX_WATCH_OWNERS) {
                    if (from_file) {
                        const auto owner = read_public_owner(owner_file, params.network);
                        if (!owner) break;
                        owners.push_back(*owner);
                    } else {
                        if (next_owner == argc) break;
                        owners.push_back(parse_address(argv[next_owner++], params.network));
                    }
                }
                if (owners.empty()) return std::nullopt;
                return WatchOwners(owners);
            };
            auto first = next_page();
            if (!first) throw Error("payment owner stream is empty");
            if (directory.empty()) directory = default_directory(params.network);
            const Node node(directory, params);
            const auto next = [&]() -> std::optional<WatchOwners> {
                if (first) return std::exchange(first, std::nullopt);
                return next_page();
            };
            const auto request = policy
                ? node.prepare_payment_batches_economical(next, change, recipient, amount, *policy)
                : rate_based
                ? node.prepare_payment_batches_at_rate(next, change, recipient, amount, fee_or_rate)
                : node.prepare_payment_batches(next, change, recipient, amount, fee_or_rate);
            write_file_new(destination, encode_payment_request(request, params.network));
            if (rate_based) print_payment(request, params.network, fee_or_rate, std::nullopt, policy ? &*policy : nullptr);
            else std::cout << hex(transaction_id(request.transaction)) << '\n';
            return 0;
        }
        if (command == "inspect-payment") {
            need(1,2);
            print_payment(decode_payment_request(read_file(argv[index], MAX_PAYMENT_REQUEST_BYTES), params.network),
                          params.network, argc-index == 2 ? std::optional<Amount>(integer(argv[index+1])) : std::nullopt);
            return 0;
        }
        if (command == "prepare-fee-bump") {
            need(4,4);
            if (plaintext || passphrase_fd >= 0) throw Error("Fee bump preparation does not accept wallet options");
            auto request = decode_payment_request(read_file(argv[index], MAX_PAYMENT_REQUEST_BYTES), params.network);
            const auto bump = prepare_fee_bump(request, hash_from_hex(argv[index+1]),
                                              parse_amount(argv[index+2]), params.network);
            write_file_new(argv[index+3], encode_payment_request(request, params.network));
            print_payment(request, params.network, std::nullopt, std::nullopt, nullptr, &bump);
            return 0;
        }
        if (command == "inspect-payment-policy") {
            need(7,7);
            const auto policy = payment_policy(argv + index + 1);
            print_payment(decode_payment_request(read_file(argv[index], MAX_PAYMENT_REQUEST_BYTES), params.network),
                          params.network, std::nullopt, std::nullopt, &policy);
            return 0;
        }
        if (command == "wallet-fee-costs") {
            need(2,2);
            const EconomicalPaymentPolicy policy{integer(argv[index]), integer(argv[index+1]), MAX_MONEY, 0};
            const auto costs = wallet_fee_costs(policy);
            std::cout << "{\"input_cost\":\"" << format_amount(costs.input_cost)
                      << "\",\"future_input_cost\":\"" << format_amount(costs.future_input_cost)
                      << "\",\"dust_threshold\":\"" << format_amount(costs.dust_threshold)
                      << "\",\"minimum_change\":\"" << format_amount(costs.minimum_change) << "\"}\n";
            return 0;
        }
        if (command == "submit") {
            need(1,2);
            const auto expected = argc-index == 2 ? std::optional<Hash>(hash_from_hex(argv[index+1])) : std::nullopt;
            const auto tx = read_reviewed_transaction(argv[index], expected);
            if (tx.network != params.network) throw Error("transaction belongs to another network");
            if (directory.empty()) directory = default_directory(params.network);
            Node node(directory, params);
            std::cout << hex(node.submit(tx)) << '\n';
            return 0;
        }
        if (command == "replace-pending") {
            need(4,4);
            const auto old_id = hash_from_hex(argv[index+1]);
            const auto expected = hash_from_hex(argv[index+2]);
            const auto tx = read_reviewed_transaction(argv[index], expected);
            const auto fee = parse_amount(argv[index+3]);
            if (tx.network != params.network) throw Error("transaction belongs to another network");
            if (directory.empty()) directory = default_directory(params.network);
            Node node(directory, params);
            std::cout << hex(node.replace_pending(old_id, tx, expected, fee)) << '\n';
            return 0;
        }
        if (command == "fee-quote") {
            need(3,3);
            const auto inputs = integer(argv[index]);
            const auto outputs = integer(argv[index+1]);
            if (inputs > MAX_INPUTS || outputs > MAX_OUTPUTS) throw Error("Fee quote count exceeds limit");
            const auto quote = quote_fee(static_cast<std::size_t>(inputs), static_cast<std::size_t>(outputs),
                                         integer(argv[index+2]));
            std::cout << "{\"bytes\":" << quote.bytes << ",\"fee\":\"" << format_amount(quote.fee) << "\"}\n";
            return 0;
        }
        if (command == "fee-observe") {
            need(0,2);
            const auto count = argc-index >= 1 ? integer(argv[index]) : MAX_FEE_OBSERVATION_BLOCKS;
            if (count == 0 || count > MAX_FEE_OBSERVATION_BLOCKS) throw Error("Fee observation requires 1..16 blocks");
            const auto tip = argc-index == 2 ? std::optional<Hash>(hash_from_hex(argv[index+1])) : std::nullopt;
            if (directory.empty()) directory = default_directory(params.network);
            const auto node = open_query_node();
            print_fee_observation(observe_fee_rate(node, count, tip));
            return 0;
        }
        if (command == "fee-estimate") {
            need(1,2);
            const auto target = integer(argv[index]);
            if (target == 0 || target > MAX_CONFIRMATION_FEE_TARGET)
                throw Error("confirmation fee target requires 1..24 blocks");
            const auto tip = argc-index == 2 ? std::optional<Hash>(hash_from_hex(argv[index+1])) : std::nullopt;
            if (directory.empty()) directory = default_directory(params.network);
            const Node node(directory, params);
            print_confirmation_fee_estimate(node.estimate_confirmation_fee(target, tip));
            return 0;
        }
        if (is_watch_command(command)) {
            if (static_cast<std::size_t>(argc-index) > MAX_WATCH_OWNERS +
                (command == "watch-utxos-economical" ? 5 : 3))
                throw Error("too many watch command arguments");
            std::vector<std::string_view> args;
            for (int i = index; i < argc; ++i) args.emplace_back(argv[i]);
            if (directory.empty()) directory = default_directory(params.network);
            run_watch_command(directory, command, args, std::cout, false, params,
                              {startup_mode, restart_anchor, disk_selected, body_policy, verified_restart});
            return 0;
        }
        if (command.starts_with("hd-")) {
            if (plaintext) throw Error("Deterministic wallets require encryption");
            if (command == "hd-init" || command == "hd-state") {
                need(1,1);
                const auto file = hd_path(argv[index]);
                Passphrase passphrase;
                read_passphrase(passphrase_fd, passphrase, command == "hd-init");
                if (command == "hd-init") TestHdWallet::create(file, passphrase.value(), params.network);
                print_hd_state(TestHdWallet::load(file, passphrase.value(), params.network), params.network);
            } else if (command == "hd-submission" || command == "hd-export-submission" ||
                       command == "hd-abandon-submission") {
                const bool inspect = command == "hd-submission";
                const bool export_file = command == "hd-export-submission";
                const int args = inspect ? 1 : export_file ? 3 : 2;
                need(args, args);
                const auto file = hd_path(argv[index]);
                const auto expected = inspect ? Hash{} : hash_from_hex(argv[index+1]);
                Passphrase passphrase;
                read_passphrase(passphrase_fd, passphrase, false);
                if (command == "hd-abandon-submission") {
                    TestHdWallet::abandon_submission(file, passphrase.value(), expected, params.network);
                    std::cout << hex(expected) << '\n';
                } else {
                    const auto saved = TestHdWallet::submission_recovery(file, passphrase.value(), params.network);
                    if (!saved) {
                        if (!inspect) throw Error("No saved submission matching the exact transaction ID");
                        std::cout << "{\"status\":\"none\"}\n";
                    } else {
                        const auto txid = transaction_id(saved->transaction);
                        if (export_file) {
                            if (txid != expected) throw Error("No saved submission matching the exact transaction ID");
                            write_file_new(hd_path(argv[index+2]), encode_transaction(saved->transaction));
                            std::cout << hex(txid) << '\n';
                        } else {
                            std::cout << "{\"status\":\"unresolved\",\"txid\":\"" << hex(txid)
                                      << "\",\"current\":";
                            print_hd_counts(saved->current);
                            std::cout << ",\"minimum\":";
                            print_hd_counts(saved->minimum_counts());
                            std::cout << ",\"issuance_suspended\":"
                                      << (saved->current.issuance_suspended ? "true" : "false");
                            if (saved->replaced) {
                                std::cout << ",\"original_txid\":\"" << hex(saved->replaced->txid)
                                          << "\",\"original_fee\":\"" << format_amount(saved->replaced->fee) << '"';
                            }
                            std::cout << "}\n";
                        }
                    }
                }
            } else if (command == "hd-address") {
                need(2,2);
                const auto file = hd_path(argv[index]);
                const auto purpose = wallet_purpose(argv[index+1]);
                Passphrase passphrase;
                read_passphrase(passphrase_fd, passphrase, false);
                print_hd_address(TestHdWallet::issue(file, passphrase.value(), purpose, params.network), params.network);
                std::cout << '\n';
            } else if (command == "hd-owners" || command == "hd-recovery-owners") {
                need(4,4);
                const auto file = hd_path(argv[index]);
                const auto purpose = wallet_purpose(argv[index+1]);
                const auto start = hd_index(argv[index+2]);
                const auto count = hd_index(argv[index+3]);
                if (count == 0 || count > MAX_HD_EXPORT_PAGE || count > MAX_HD_WALLET_COUNT - start)
                    throw Error("invalid owner export range");
                Passphrase passphrase;
                read_passphrase(passphrase_fd, passphrase, false);
                const auto owners = command == "hd-owners"
                    ? TestHdWallet::export_owners(file, passphrase.value(), purpose, start, count, params.network)
                    : TestHdWallet::recovery_owners(file, passphrase.value(), purpose, start, count, params.network);
                std::cout << '[';
                bool first = true;
                for (const auto& owner : owners) {
                    if (!first) std::cout << ',';
                    first = false;
                    print_hd_address(owner, params.network);
                }
                std::cout << "]\n";
            } else if (command == "hd-recovery-scan" || command == "hd-recovery-scan-indexed" ||
                       command == "hd-recovery-scan-rpc") {
                need(3,4);
                const auto file = hd_path(argv[index]);
                const HdWalletState bounds{hd_index(argv[index+1]), hd_index(argv[index+2])};
                const auto tip = argc-index == 4 ? std::optional<Hash>(hash_from_hex(argv[index+3])) : std::nullopt;
                Passphrase passphrase;
                read_passphrase(passphrase_fd, passphrase, false);
                if (directory.empty()) directory = default_directory(params.network);
                print_hd_recovery(bounds, params.network, [&](const auto& visit) {
                    if (command == "hd-recovery-scan-rpc") {
                        const LocalRpcClient client(directory, params);
                        return TestHdWallet::scan_recovery_rpc(file, passphrase.value(), client, bounds,
                                                               visit, tip, params.network);
                    }
                    const auto node = open_query_node();
                    if (command == "hd-recovery-scan")
                        return TestHdWallet::scan_recovery(file, passphrase.value(), node, bounds,
                                                           visit, tip, params.network);
                    if (tip && *tip != node.chain().tip()) throw Error("recovery tip changed; restart the scan");
                    const WalletHistoryIndex history(node);
                    return TestHdWallet::scan_recovery_indexed(file, passphrase.value(), history, bounds,
                                                               visit, tip, params.network);
                });
            } else if (command == "hd-advance-recovery" || command == "hd-resume-issuance") {
                need(3,3);
                if (command == "hd-resume-issuance" && !supports_wallet_issuance_suspension(params.network))
                    throw Error("issuance resumption is unavailable on the selected network");
                const auto file = hd_path(argv[index]);
                const HdWalletState state{hd_index(argv[index+1]), hd_index(argv[index+2])};
                Passphrase passphrase;
                read_passphrase(passphrase_fd, passphrase, false);
                if (command == "hd-resume-issuance")
                    TestHdWallet::resume_issuance(file, passphrase.value(), state, params.network);
                else TestHdWallet::advance_recovery(file, passphrase.value(), state, params.network);
                print_hd_state(TestHdWallet::load(file, passphrase.value(), params.network), params.network);
            } else if (command == "hd-rotate-passphrase") {
                need(1,1);
                const auto file = hd_path(argv[index]);
                Passphrase old_passphrase, new_passphrase;
                read_passphrase(passphrase_fd, old_passphrase, false);
                read_passphrase(passphrase_fd, new_passphrase, true);
                print_hd_state(TestHdWallet::rotate_passphrase(file, old_passphrase.value(),
                    new_passphrase.value(), params.network), params.network);
            } else if (command == "hd-backup" || command == "hd-restore") {
                need(2,2);
                const auto source = hd_path(argv[index]);
                const auto destination = hd_path(argv[index+1]);
                Passphrase source_passphrase, destination_passphrase;
                read_passphrase(passphrase_fd, source_passphrase, false);
                read_passphrase(passphrase_fd, destination_passphrase, true);
                TestHdWallet::backup(source, source_passphrase.value(), destination, destination_passphrase.value(),
                                     params.network);
                print_hd_state(TestHdWallet::load(destination, destination_passphrase.value(), params.network),
                               params.network);
            } else if (command == "hd-sign-payment") {
                need(8,8);
                const auto file = hd_path(argv[index]);
                const auto change_index = hd_index(argv[index+1]);
                const auto request = decode_payment_request(read_file(argv[index+2], MAX_PAYMENT_REQUEST_BYTES),
                                                            params.network);
                const auto txid = hash_from_hex(argv[index+3]);
                const auto recipient = parse_address(argv[index+4], params.network);
                const auto amount = parse_amount(argv[index+5]);
                const auto fee = parse_amount(argv[index+6]);
                const auto destination = hd_path(argv[index+7]);
                const auto checked = inspect_payment_request(request, params.network);
                if (request.mode != PaymentRequestMode::multi_owner || checked.txid != txid ||
                    checked.intent.recipient != recipient || checked.intent.amount != amount || checked.intent.fee != fee)
                    throw Error("payment request does not match the reviewed payment intent");
                if (wallet_exists(destination)) throw Error("transaction destination already exists");
                Passphrase passphrase;
                read_passphrase(passphrase_fd, passphrase, false);
                const auto tx = TestHdWallet::sign_payment(file, passphrase.value(), request,
                    change_index, txid, recipient, amount, fee, {}, params.network);
                write_file_new(destination, encode_transaction(tx));
                std::cout << hex(transaction_id(tx)) << '\n';
            } else if (command == "hd-prepare-vault-rate" || command == "hd-prepare-vault-policy") {
                const bool economical = command == "hd-prepare-vault-policy";
                const int extra = economical ? 5 : 0;
                need(5 + extra,5 + extra);
                const auto file = hd_path(argv[index]);
                const auto recipient = parse_address(argv[index+1], params.network);
                const auto amount = parse_amount(argv[index+2]);
                const auto rate = integer(argv[index+3]);
                const auto policy = economical ? std::optional(payment_policy(argv + index + 3)) : std::nullopt;
                const auto destination = hd_path(argv[index+4+extra]);
                if (amount == 0 || quote_fee(1, 1, rate).fee > MAX_MONEY - amount || is_zero(recipient))
                    throw Error("invalid payment amount, recipient or fee rate");
                if (wallet_exists(destination)) throw Error("payment request destination already exists");
                if (directory.empty()) directory = default_directory(params.network);
                const Node node(directory, params);
                Passphrase passphrase;
                read_passphrase(passphrase_fd, passphrase, false);
                const auto prepared = policy
                    ? TestHdWallet::prepare_payment_economical(file, passphrase.value(), node, recipient, amount, *policy, params.network)
                    : TestHdWallet::prepare_payment_at_rate(file, passphrase.value(), node,
                    recipient, amount, rate, params.network);
                write_file_new(destination, encode_payment_request(prepared.request, params.network));
                print_payment(prepared.request, params.network, rate, prepared.change.index, policy ? &*policy : nullptr);
            } else if (command == "hd-replace-pending") {
                need(7,7);
                const auto file = hd_path(argv[index]);
                const auto change_index = hd_index(argv[index+1]);
                const auto original_id = hash_from_hex(argv[index+2]);
                const auto expected = hash_from_hex(argv[index+3]);
                const PaymentIntent intent{{}, parse_address(argv[index+4], params.network),
                                           parse_amount(argv[index+5]), parse_amount(argv[index+6])};
                if (directory.empty()) directory = default_directory(params.network);
                Node node(directory, params);
                Passphrase passphrase;
                read_passphrase(passphrase_fd, passphrase, false);
                TestHdWallet::submit_replacement(file, passphrase.value(), node, change_index, original_id, expected,
                    intent, [&](const Transaction& tx, const HdWalletAddress& change, const ReplacedPayment& original) {
                        std::cout << "{\"txid\":\"" << hex(transaction_id(tx)) << "\",\"original_txid\":\"" << hex(original.txid)
                                  << "\",\"original_fee\":\"" << format_amount(original.fee)
                                  << "\",\"amount\":\"" << format_amount(intent.amount)
                                  << "\",\"fee\":\"" << format_amount(intent.fee)
                                  << "\",\"change_amount\":\"" << format_amount(tx.outputs.size() == 2 ? tx.outputs[1].amount : 0)
                                  << "\",\"change\":";
                        print_hd_address(change, params.network);
                        std::cout << "}\n" << std::flush;
                        if (!std::cout) throw Error("Cannot write replacement receipt");
                    }, params.network);
            } else if (command == "hd-send" || command == "hd-create-payment") {
                const bool save = command == "hd-create-payment";
                need(save ? 5 : 4, save ? 5 : 4);
                const auto file = hd_path(argv[index]);
                const auto recipient = parse_address(argv[index+1], params.network);
                const auto amount = parse_amount(argv[index+2]);
                const auto fee = parse_amount(argv[index+3]);
                if (amount == 0 || fee > MAX_MONEY - amount || is_zero(recipient)) throw Error("invalid payment intent");
                if (save && wallet_exists(hd_path(argv[index+4]))) throw Error("transaction destination already exists");
                if (directory.empty()) directory = default_directory(params.network);
                Node node(directory, params);
                Passphrase passphrase;
                read_passphrase(passphrase_fd, passphrase, false);
                const auto receipt = [&](const Transaction& tx, const HdWalletAddress& change) {
                    std::cout << "{\"txid\":\"" << hex(transaction_id(tx)) << "\",\"amount\":\"" << format_amount(amount)
                              << "\",\"fee\":\"" << format_amount(fee) << "\",\"input_count\":" << tx.inputs.size()
                              << ",\"change_amount\":\"" << format_amount(tx.outputs.size() == 2 ? tx.outputs[1].amount : 0)
                              << "\",\"change\":";
                    print_hd_address(change, params.network);
                    std::cout << "}\n" << std::flush;
                    if (!std::cout) throw Error("Cannot write payment receipt");
                };
                if (save) {
                    const auto prepared = TestHdWallet::prepare_payment(file, passphrase.value(), node,
                        recipient, amount, fee, params.network);
                    const auto tx = TestHdWallet::sign_payment(file, passphrase.value(), prepared.request,
                        prepared.change.index, transaction_id(prepared.request.transaction), recipient,
                        amount, fee, prepared.input_owners, params.network);
                    node.validate_payment(tx);
                    write_file_new(argv[index+4], encode_transaction(tx));
                    receipt(tx, prepared.change);
                } else {
                    TestHdWallet::submit_payment(file, passphrase.value(), node, recipient, amount, fee,
                                                 receipt, params.network);
                }
            } else if (command == "hd-migrate-payment") {
                need(5,5);
                const auto source = hd_path(argv[index]);
                const auto destination = hd_path(argv[index+1]);
                const auto amount = parse_amount(argv[index+2]);
                const auto fee = parse_amount(argv[index+3]);
                if (amount == 0 || fee > MAX_MONEY - amount) throw Error("invalid migration amount or fee");
                if (wallet_exists(hd_path(argv[index+4]))) throw Error("transaction destination already exists");
                if (directory.empty()) directory = default_directory();
                Node node(directory);
                Passphrase source_passphrase, destination_passphrase;
                read_passphrase(passphrase_fd, source_passphrase, false);
                read_passphrase(passphrase_fd, destination_passphrase, false);
                const auto legacy = [&]() {
                    const wallet_file::Lock lock(source.parent_path().empty() ? std::filesystem::path(".") : source.parent_path());
                    return KeyPair::load_encrypted(source, source_passphrase.value());
                }();
                const auto recipient = RegtestHdWallet::issue(destination, destination_passphrase.value(), WalletPurpose::receive);
                const auto tx = node.payment(legacy, recipient.owner, amount, fee);
                write_file_new(argv[index+4], encode_transaction(tx));
                std::cout << "{\"txid\":\"" << hex(transaction_id(tx)) << "\",\"amount\":\"" << format_amount(amount)
                          << "\",\"fee\":\"" << format_amount(fee) << "\",\"recipient\":";
                print_hd_address(recipient);
                std::cout << "}\n";
            } else throw Error("unknown deterministic wallet command; use --help");
            return 0;
        }
        if (command == "reindex" || command == "enable-branch-state" || command == "enable-block-metadata" ||
            command == "separate-block-bodies" || command == "enable-undo-omissions" ||
            command == "restart-anchor")
            need(0,0);
        if (directory.empty()) directory = default_directory(params.network);
        if (command == "restart-anchor" && !std::filesystem::is_regular_file(directory / "chainstate.required"))
            throw Error("local restart anchors require an existing activated branch state");
        if (command == "collect-branch-garbage" && !std::filesystem::exists(directory / "chainstate.required"))
            throw Error("branch collection requires an existing chainstate directory");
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
        if (command == "sign-payment") {
            need(6,6);
            if (plaintext) throw Error("Offline payment signing requires an encrypted wallet");
            const auto txid = hash_from_hex(argv[index+1]);
            const auto recipient = parse_address(argv[index+2], REGTEST_NETWORK);
            const auto amount = parse_amount(argv[index+3]);
            const auto fee = parse_amount(argv[index+4]);
            const auto request = decode_payment_request(read_file(argv[index], MAX_PAYMENT_REQUEST_BYTES));
            const auto checked = inspect_payment_request(request);
            const auto& intent = checked.intent;
            if (checked.txid != txid || intent.recipient != recipient || intent.amount != amount || intent.fee != fee)
                throw Error("payment request does not match the reviewed transaction, recipient, amount and fee");
            const wallet_file::Lock lock(directory);
            const auto tx = sign_payment_request(request, read_wallet(), txid, recipient, amount, fee);
            write_file_new(argv[index+5], encode_transaction(tx));
            std::cout << hex(transaction_id(tx)) << '\n';
            return 0;
        }
        const bool wallet_command = command == "init" || command == "address" ||
            command == "wallet-backup" || command == "wallet-restore" || command == "wallet-migrate" ||
            command == "wallet-passphrase-change";
        if (wallet_command) {
            const bool file_argument = command == "wallet-backup" || command == "wallet-restore";
            need(file_argument ? 1 : 0, file_argument || command == "address" ? 1 : 0);
            AddressFormat format = AddressFormat::legacy;
            if (command == "address" && index < argc) {
                const std::string_view arg(argv[index]);
                if (arg == "bech32m") format = AddressFormat::bech32m;
                else if (arg != "legacy") throw Error("address format must be legacy or bech32m");
            }
            if (plaintext && (file_argument || command == "wallet-migrate" || command == "wallet-passphrase-change"))
                throw Error("Wallet backup, migration, restore and passphrase rotation require encryption");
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
            } else if (command == "wallet-passphrase-change") {
                if (!wallet_exists(wallet_path)) throw Error("No encrypted wallet to rotate");
                Passphrase old_passphrase, new_passphrase;
                read_passphrase(passphrase_fd, old_passphrase, false);
                read_passphrase(passphrase_fd, new_passphrase, true);
                const auto owner = KeyPair::rotate_encrypted(wallet_path, old_passphrase.value(),
                                                             new_passphrase.value());
                std::cerr << "Create and verify a new encrypted backup. Earlier backups and any plaintext copies still grant access to this key.\n";
                std::cout << address(owner) << '\n';
            } else if (command == "wallet-backup") {
                Passphrase passphrase;
                read_passphrase(passphrase_fd, passphrase, false);
                const auto key = KeyPair::load_encrypted(wallet_path, passphrase.value());
                key.save_encrypted(argv[index], passphrase.value());
                std::cout << address(key.owner()) << '\n';
            } else {
                std::cout << address(read_wallet().owner(), REGTEST_NETWORK, format) << '\n';
            }
            return 0;
        }
        if (command == "chain-anchors") {
            need(2,9);
            if (passphrase_fd >= 0) throw Error("Chain anchors do not accept wallet secrets");
            const auto tip = hash_from_hex(argv[index]);
            std::vector<std::uint64_t> heights;
            for (int i = index + 1; i < argc; ++i) {
                const auto height = integer(argv[i]);
                if (std::find(heights.begin(), heights.end(), height) != heights.end())
                    throw Error("duplicate chain anchor height");
                heights.push_back(height);
            }
            const Node node(directory, params);
            const auto& chain = node.chain();
            if (chain.tip() != tip) throw Error("selected tip changed");
            std::vector<Hash> anchors;
            for (const auto height : heights) anchors.push_back(chain.active_id(height));
            std::cout << "{\"network\":\"" << test_network_name(params.network)
                      << "\",\"height\":" << chain.tip_header().height
                      << ",\"tip\":\"" << hex(chain.tip())
                      << "\",\"chainwork\":\"" << hex(chain.work()) << "\",\"anchors\":[";
            for (std::size_t i = 0; i < heights.size(); ++i) {
                if (i != 0) std::cout << ',';
                std::cout << "{\"height\":" << heights[i] << ",\"hash\":\"" << hex(anchors[i]) << "\"}";
            }
            std::cout << "]}\n";
            return 0;
        }
        const auto mode = command == "reindex" ? ChainstateMode::reindex :
            command == "enable-branch-state" ? ChainstateMode::persistent_branches :
            command == "enable-block-metadata" ? ChainstateMode::block_metadata :
            command == "separate-block-bodies" ? ChainstateMode::separate_bodies :
            command == "enable-undo-omissions" ? ChainstateMode::undo_omissions : startup_mode;
        Node node(directory, params, mode, {}, unix_time, restart_anchor, disk_selected, body_policy,
                  verified_restart);
        const auto load_wallet = [&]() {
            const wallet_file::Lock lock(directory);
            return read_wallet();
        };
        if (command == "restart-anchor") {
            const auto anchor = node.restart_anchor();
            std::cout << anchor.blocks << ':' << hex(anchor.digest) << '\n';
        } else if (command == "info" || command == "verify" || command == "reindex" || command == "enable-branch-state" ||
                   command == "enable-block-metadata" || command == "separate-block-bodies" ||
                   command == "enable-undo-omissions") {
            need(0,0);
            if (command == "verify") node.verify();
            print_info(node);
        } else if (command == "collect-branch-garbage") {
            const auto report = node.collect_branch_garbage(restart_anchor, branch_gc_limit);
            std::cout << "{\"roots_verified\":" << report.roots_verified
                      << ",\"nodes_retained\":" << report.nodes_retained
                      << ",\"nodes_removed\":" << report.nodes_removed;
            if (restart_anchor) std::cout << ",\"roots_anchored\":" << report.roots_anchored;
            if (report.roots_omitted) std::cout << ",\"roots_omitted\":" << report.roots_omitted;
            if (branch_gc_limit) std::cout << ",\"unreachable_remaining\":" << report.unreachable_remaining;
            std::cout << "}\n";
        } else if (command == "balance") {
            need(0,1);
            const auto owner = index == argc ? load_wallet().owner() : parse_address(argv[index], node.chain().params().network);
            const auto funds = node.balances(owner);
            std::cout << "{\"confirmed\":\"" << format_amount(funds.confirmed)
                      << "\",\"mature_next_block\":\"" << format_amount(funds.mature_next_block) << "\"}\n";
        } else if (command == "mine") {
            need(1,2);
            const auto count = integer(argv[index]);
            if (count == 0 || count > 10'000) throw Error("mine count must be in 1..10000");
            const auto owner = argc-index == 2 ? parse_address(argv[index+1], node.chain().params().network) : load_wallet().owner();
            for (std::uint64_t i=0; i<count; ++i) node.mine(owner);
            print_info(node);
        } else if (command == "send" || command == "create-payment") {
            const bool file = command == "create-payment";
            need(file ? 4 : 3, file ? 4 : 3);
            const auto recipient = parse_address(argv[index], node.chain().params().network);
            const auto tx = node.payment(load_wallet(), recipient,
                                         parse_amount(argv[index+1]), parse_amount(argv[index+2]));
            if (file) write_file_new(argv[index+3], encode_transaction(tx));
            else node.submit(tx);
            std::cout << hex(transaction_id(tx)) << '\n';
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
