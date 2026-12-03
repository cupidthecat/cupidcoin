// Copyright (c) 2026 The CupidCoin developers. Distributed under the MIT license.
#include "branch_support.hpp"
#include "watch_cli.hpp"
#include <fstream>
#include <iostream>
#include <sstream>

namespace {
using namespace branch_test;

std::string run(const std::filesystem::path& directory, std::string_view command,
                std::initializer_list<std::string_view> args) {
    std::ostringstream output;
    run_watch_command(directory, command, {args.begin(), args.size()}, output);
    return output.str();
}

void reject_before_open(const std::filesystem::path& directory, std::string_view command,
                        std::initializer_list<std::string_view> args, std::string_view reason = {}) {
    std::ostringstream output;
    rejects(command, [&] {
        run_watch_command(directory, command, {args.begin(), args.size()}, output);
    }, reason);
    require(output.str().empty() && !std::filesystem::exists(directory),
            "invalid watch arguments neither emit results nor open the node");
}

void check_commitment() {
    Hash first{}, second{};
    first.fill(1);
    second.fill(2);
    // Independent SHA3-384 vector: u32le(tag length), tag, 48 0x01, 48 0x02.
    const std::string expected =
        "2e0bcc363897525cac42ab29b9ff14a8c1c37f2a07dd88729862b2ad21a5a2a61a8749c9e768c757904b0160436f4a8b";
    require(hex(WatchOwners(std::array{second, first}).commitment()) == expected,
            "watch commitment matches the independent tagged-hash vector");
    require(WatchOwners(std::array{first, second}).commitment() != WatchOwners(std::array<Hash, 1>{first}).commitment(),
            "different owner sets have distinct commitments");
}

void check_invalid(const std::filesystem::path& directory, const std::string& alice, const std::string& alias) {
    require(is_watch_command("watch-balance") && is_watch_command("watch-history") &&
            is_watch_command("watch-pending") && is_watch_command("watch-utxos") &&
            !is_watch_command("history"), "watch command recognition");
    reject_before_open(directory, "history", {alice}, "unknown");
    reject_before_open(directory, "watch-balance", {}, "1..256");
    reject_before_open(directory, "watch-pending", {"invalid"});
    reject_before_open(directory, "watch-balance", {alice, alias}, "duplicate");
    reject_before_open(directory, "watch-balance", {std::string(113, 'a')}, "length");
    reject_before_open(directory, "watch-history", {"1", "1"});
    reject_before_open(directory, "watch-history", {"0", "1", alice});
    reject_before_open(directory, "watch-history", {"+1", "1", alice});
    reject_before_open(directory, "watch-history", {"1", "0", alice});
    reject_before_open(directory, "watch-history", {"1", "17", alice});
    reject_before_open(directory, "watch-history", {"18446744073709551616", "1", alice});
    reject_before_open(directory, "watch-history", {"--cursor", "v1:invalid", "1", alice}, "cursor");
    reject_before_open(directory, "watch-history", {"--cursor", "1", "1"});
    reject_before_open(directory, "watch-utxos", {"1"});
    reject_before_open(directory, "watch-utxos", {"0", alice});
    reject_before_open(directory, "watch-utxos", {"129", alice});
    reject_before_open(directory, "watch-utxos", {"--cursor", "u1:invalid", "1", alice}, "cursor");
    reject_before_open(directory, "watch-utxos", {"1", alice, alias}, "duplicate");
    reject_before_open(directory, "watch-utxos-economical", {"-1", "1000", "1", alice});
    reject_before_open(directory, "watch-utxos-economical", {"1000", "18446744073709551615", "1", alice});
    std::vector<std::string_view> oversized(MAX_WATCH_OWNERS + 1, alice);
    std::ostringstream output;
    rejects("oversized watch set", [&] {
        run_watch_command(directory, "watch-pending", oversized, output);
    }, "1..256");
    require(output.str().empty() && !std::filesystem::exists(directory), "oversized set does not open node");
}

void check_limit(const std::filesystem::path& directory) {
    std::vector<std::string> addresses;
    addresses.reserve(MAX_WATCH_OWNERS);
    for (std::size_t index = 0; index < MAX_WATCH_OWNERS; ++index) {
        Hash owner{};
        owner[0] = static_cast<Byte>(index);
        owner[1] = 1;
        addresses.push_back(address(owner));
    }
    std::vector<std::string_view> args(addresses.begin(), addresses.end());
    std::ostringstream output;
    run_watch_command(directory, "watch-pending", args, output);
    require(output.str().ends_with(",\"tip_height\":0,\"entries\":[]}\n"),
            "maximum finite owner set is accepted");
}

void check_commands(const std::filesystem::path& directory, const std::filesystem::path& invalid_directory,
                    const KeyPair& alice, const KeyPair& bob) {
    const auto alice_address = address(alice.owner());
    const auto alice_alias = address(alice.owner(), REGTEST_NETWORK, AddressFormat::bech32m);
    const auto bob_address = address(bob.owner());
    check_invalid(invalid_directory, alice_address, alice_alias);
    const auto other = KeyPair::generate().owner();
    const auto digest = hex(WatchOwners(std::array{alice.owner(), bob.owner()}).commitment());
    Block first, second;
    Hash tip{};
    Transaction pending;
    {
        // Use the executable's unmodified regtest maturity, not the short
        // maturity fixture used by the backend tests.
        Node node(directory);
        first = node.mine(alice.owner(), now);
        second = node.mine(bob.owner(), now + 1);
        for (std::uint64_t height = 3; height <= 100; ++height)
            node.mine(other, now + height);
        pending = node.payment(alice, bob.owner(), 7 * COIN, 1000);
        node.submit(pending);
        tip = node.chain().tip();
    }
    const auto common = "{\"owner_set\":\"" + digest + "\",\"tip\":\"" + hex(tip) + "\",\"tip_height\":100";
    const auto balance = run(directory, "watch-balance", {alice_address, bob_address});
    require(balance == common + ",\"confirmed\":\"100.00000000\",\"mature_next_block\":\"50.00000000\"}\n",
            "balance uses exact decimal strings and includes reserved mature funds");
    require(run(directory, "watch-balance", {bob_address, alice_alias}) == balance,
            "order and address encodings do not change the owner set or result");
    require(!std::filesystem::exists(directory / "wallet.pem") &&
            !std::filesystem::exists(directory / "wallet.cpw"),
            "watch commands do not create wallet files");
    {
        std::ofstream wallet(directory / "wallet.cpw");
        wallet << "intentionally invalid wallet";
        require(static_cast<bool>(wallet), "write invalid wallet fixture");
    }
    require(run(directory, "watch-pending", {alice_address, bob_address}) ==
            common + ",\"entries\":[{\"txid\":\"" + hex(transaction_id(pending)) +
            "\",\"received\":\"49.99999000\",\"spent\":\"50.00000000\"}]}\n",
            "pending internal transfer appears once with gross exact amounts");
    const auto alice_first = alice.owner() < bob.owner();
    const auto alice_coin = "{\"txid\":\"" + hex(transaction_id(first.transactions[0])) +
        "\",\"index\":0,\"owner\":\"" + hex(alice.owner()) +
        "\",\"amount\":\"50.00000000\",\"height\":1,\"coinbase\":true,\"mature_next_block\":true,\"reserved\":true}";
    const auto bob_coin = "{\"txid\":\"" + hex(transaction_id(second.transactions[0])) +
        "\",\"index\":0,\"owner\":\"" + hex(bob.owner()) +
        "\",\"amount\":\"50.00000000\",\"height\":2,\"coinbase\":true,\"mature_next_block\":false,\"reserved\":false}";
    const auto utxo_prefix = "u1:" + digest + ':' + hex(tip) + ':' +
        hex(alice_first ? alice.owner() : bob.owner()) + ':' +
        hex(transaction_id((alice_first ? first : second).transactions[0])) + ':';
    const auto utxo_cursor = utxo_prefix + "0";
    require(run(directory, "watch-utxos", {"1", alice_address, bob_address}) ==
            common + ",\"cursor\":\"" + utxo_cursor + "\",\"entries\":[" +
            (alice_first ? alice_coin : bob_coin) + "]}\n",
            "UTXO page returns one exact row, maturity, reservation and cursor");
    require(run(directory, "watch-utxos", {"--cursor", utxo_cursor, "1", bob_address, alice_alias}) ==
            common + ",\"cursor\":null,\"entries\":[" + (alice_first ? bob_coin : alice_coin) + "]}\n",
            "UTXO continuation resumes in owner order across invocations");
    require(run(directory, "watch-utxos", {"128", alice_address, bob_address}) ==
            common + ",\"cursor\":null,\"entries\":[" + (alice_first ? alice_coin : bob_coin) +
            ',' + (alice_first ? bob_coin : alice_coin) + "]}\n",
            "UTXO full page includes both selected coins without duplicates or pending receipts");
    const auto assessed = run(directory, "watch-utxos-economical", {"1000", "2000", "128", alice_address, bob_address});
    require(assessed.find("\"input_cost\":\"0.00005325\"") != std::string::npos &&
            assessed.find("\"dust_threshold\":\"0.00010766\"") != std::string::npos &&
            assessed.find("\"effective_value\":\"49.99994675\"") != std::string::npos &&
            assessed.find("\"dust_at_future_rate\":false,\"economical_now\":true,\"eligible_now\":false") != std::string::npos &&
            assessed.find("\"eligible_now\":true") == std::string::npos,
            "assessment distinguishes economic value from maturity and reservations");
    require(run(directory, "watch-utxos-economical", {"0", "0", "--cursor", utxo_cursor, "1", bob_address, alice_alias})
                .find("\"effective_value\":\"50.00000000\"") != std::string::npos,
            "zero-rate assessment continues the same public page without changing cursor identity");
    reject_before_open(invalid_directory, "watch-utxos", {"--cursor", utxo_cursor, "1", alice_address}, "owner set");
    reject_before_open(invalid_directory, "watch-utxos",
                       {"--cursor", utxo_prefix + "128", "1", alice_address, bob_address}, "anchor");
    reject_before_open(invalid_directory, "watch-utxos",
                       {"--cursor", utxo_prefix + "01", "1", alice_address, bob_address}, "anchor");
    reject_before_open(invalid_directory, "watch-utxos",
                       {"--cursor", "u2:" + utxo_cursor.substr(3), "1", alice_address, bob_address}, "cursor");
    reject_before_open(invalid_directory, "watch-utxos",
                       {"--cursor", utxo_prefix + "18446744073709551616", "1", alice_address, bob_address});
    reject_before_open(invalid_directory, "watch-utxos",
                       {"--cursor", "u1:" + digest + ':' + hex(tip) + ':' + hex(other) + ':' +
                        hex(transaction_id(first.transactions[0])) + ":0", "1", alice_address, bob_address}, "anchor");
    rejects("UTXO cursor nonexistent selected outpoint", [&] {
        run(directory, "watch-utxos", {"--cursor", utxo_prefix + "1", "1", alice_address, bob_address});
    }, "anchor");
    const auto cursor = "v1:" + digest + ':' + hex(tip) + ":2";
    const auto first_page = run(directory, "watch-history", {"1", "1", alice_address, bob_address});
    require(first_page == common + ",\"first_height\":1,\"next_height\":2,\"cursor\":\"" + cursor +
            "\",\"entries\":[{\"txid\":\"" + hex(transaction_id(first.transactions[0])) +
            "\",\"block\":\"" + hex(id(first)) + "\",\"height\":1,\"confirmations\":100,\"coinbase\":true,"
            "\"received\":\"50.00000000\",\"spent\":\"0.00000000\"}]}\n",
            "history returns the exact first page and serialized cursor");
    require(run(directory, "watch-history", {"--cursor", cursor, "1", bob_address, alice_alias}) ==
            common + ",\"first_height\":2,\"next_height\":3,\"cursor\":\"v1:" + digest + ':' + hex(tip) +
            ":3\",\"entries\":[{\"txid\":\"" + hex(transaction_id(second.transactions[0])) +
            "\",\"block\":\"" + hex(id(second)) + "\",\"height\":2,\"confirmations\":99,\"coinbase\":true,"
            "\"received\":\"50.00000000\",\"spent\":\"0.00000000\"}]}\n",
            "cursor resumes across node opens with equivalent owner set");
    const auto final_cursor = "v1:" + digest + ':' + hex(tip) + ":100";
    require(run(directory, "watch-history", {"--cursor", final_cursor, "1", alice_address, bob_address}) ==
            common + ",\"first_height\":100,\"next_height\":null,\"cursor\":null,\"entries\":[]}\n",
            "final empty page emits null cursor and next height");
    reject_before_open(invalid_directory, "watch-history", {"--cursor", cursor, "1", alice_address}, "owner set");
    reject_before_open(invalid_directory, "watch-history",
                       {"--cursor", "v1:" + digest + ':' + hex(tip) + ":02", "1", alice_address, bob_address},
                       "noncanonical");
    reject_before_open(invalid_directory, "watch-history",
                       {"--cursor", "v2:" + digest + ':' + hex(tip) + ":2", "1", alice_address, bob_address},
                       "cursor");
    reject_before_open(invalid_directory, "watch-history",
                       {"--cursor", "v1:" + digest + ':' + hex(tip) + ":18446744073709551616", "1",
                        alice_address, bob_address}, "positive");
    rejects("out-of-range cursor", [&] {
        run(directory, "watch-history", {"--cursor", "v1:" + digest + ':' + hex(tip) + ":102", "1",
                                         alice_address, bob_address});
    }, "beyond");
    {
        Node node(directory);
        // A branch from height 99 wins at height 101, invalidating a prior cursor.
        const auto parent = node.chain().header(node.chain().active_id(99));
        const auto competing = candidate(parent, other, 901);
        node.accept_block(competing, now + 1000);
        const auto winner = candidate(competing.header, other, 902);
        node.accept_block(winner, now + 1000);
        require(node.chain().tip() == id(winner), "competing branch becomes selected");
    }
    std::ostringstream failed;
    const std::array<std::string_view, 5> resume{"--cursor", cursor, "1", alice_address, bob_address};
    rejects("stale cursor after reorganization", [&] {
        run_watch_command(directory, "watch-history", resume, failed);
    }, "tip changed");
    require(failed.str().empty(), "stale cursor emits no partial history");
    const std::array<std::string_view, 5> resume_utxos{"--cursor", utxo_cursor, "1", alice_address, bob_address};
    rejects("stale UTXO cursor after reorganization", [&] {
        run_watch_command(directory, "watch-utxos", resume_utxos, failed);
    }, "tip changed");
    require(failed.str().empty(), "stale UTXO cursor emits no partial page");
    std::ifstream wallet(directory / "wallet.cpw");
    std::string contents;
    std::getline(wallet, contents);
    require(contents == "intentionally invalid wallet" && !std::filesystem::exists(directory / "wallet.pem"),
            "watch commands ignore and preserve an existing invalid wallet");
}
} // namespace

int main() {
    try {
        TemporaryDirectory temporary;
        check_commitment();
        check_commands(temporary.path / "node", temporary.path / "invalid",
                       KeyPair::generate(), KeyPair::generate());
        check_limit(temporary.path / "max-owners");
        std::cout << checks << " watch CLI checks passed\n";
        return 0;
    } catch (const std::exception& error) {
        std::cerr << error.what() << '\n';
        return 1;
    }
}
