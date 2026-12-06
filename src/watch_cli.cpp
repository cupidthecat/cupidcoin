// Copyright (c) 2026 The CupidCoin developers. Distributed under the MIT license.
#include "watch_cli.hpp"
#include "cupid/node.hpp"
#include "cupid/amount.hpp"
#include "cupid/local_rpc.hpp"
#include "cupid/wallet_history_index.hpp"
#include <charconv>
#include <iomanip>
#include <locale>
#include <sstream>

namespace cupid {
namespace {
constexpr std::size_t HASH_HEX = Hash{}.size() * 2;
constexpr std::size_t MAX_DECIMAL_DIGITS = 20; // uint64_t
constexpr std::size_t MAX_ADDRESS_LENGTH = 112; // Legacy address; Bech32m is shorter.

std::uint64_t unsigned_integer(std::string_view text, bool positive = false) {
    const auto error = positive ? "expected a positive unsigned decimal integer" : "expected an unsigned decimal integer";
    if (text.empty() || text.size() > MAX_DECIMAL_DIGITS)
        throw Error(error);
    std::uint64_t value = 0;
    const auto result = std::from_chars(text.data(), text.data() + text.size(), value);
    if (result.ec != std::errc{} || result.ptr != text.data() + text.size() || (positive && value == 0))
        throw Error(error);
    return value;
}

std::uint64_t positive_integer(std::string_view text) {
    return unsigned_integer(text, true);
}

WatchOwners parse_owners(std::span<const std::string_view> addresses, std::uint32_t network) {
    if (addresses.empty() || addresses.size() > MAX_WATCH_OWNERS)
        throw Error("watch commands require 1..256 distinct addresses on the selected network");
    std::vector<Hash> owners;
    owners.reserve(addresses.size());
    for (const auto address : addresses) {
        if (address.size() > MAX_ADDRESS_LENGTH) throw Error("invalid watch address length");
        owners.push_back(parse_address(std::string(address), network));
    }
    return WatchOwners(owners);
}

struct Cursor {
    Hash owner_set;
    Hash tip;
    std::uint64_t next_height;
};

Cursor parse_cursor(std::string_view text) {
    constexpr std::string_view prefix = "v1:";
    constexpr auto fixed = prefix.size() + 2 * (HASH_HEX + 1);
    if (text.size() <= fixed || text.size() > fixed + MAX_DECIMAL_DIGITS ||
        !text.starts_with(prefix) || text[prefix.size() + HASH_HEX] != ':' ||
        text[fixed - 1] != ':')
        throw Error("invalid watch history cursor");
    const auto owners_text = text.substr(prefix.size(), HASH_HEX);
    const auto tip_text = text.substr(prefix.size() + HASH_HEX + 1, HASH_HEX);
    const auto height_text = text.substr(fixed);
    const auto owner_set = hash_from_hex(std::string(owners_text));
    const auto tip = hash_from_hex(std::string(tip_text));
    const auto height = positive_integer(height_text);
    if (hex(owner_set) != owners_text || hex(tip) != tip_text ||
        std::to_string(height) != height_text || is_zero(tip))
        throw Error("noncanonical watch history cursor");
    return {owner_set, tip, height};
}

std::string encode_cursor(const Hash& owner_set, const Hash& tip, std::uint64_t next_height) {
    return "v1:" + hex(owner_set) + ':' + hex(tip) + ':' + std::to_string(next_height);
}

WatchUtxoCursor parse_utxo_cursor(std::string_view text) {
    constexpr std::string_view prefix = "u1:";
    constexpr auto fixed = prefix.size() + 4 * (HASH_HEX + 1);
    if (text.size() <= fixed || text.size() > fixed + MAX_DECIMAL_DIGITS || !text.starts_with(prefix))
        throw Error("invalid watch UTXO cursor");
    std::array<Hash, 4> hashes{};
    for (std::size_t i = 0; i < hashes.size(); ++i) {
        const auto offset = prefix.size() + i * (HASH_HEX + 1);
        if (text[offset + HASH_HEX] != ':') throw Error("invalid watch UTXO cursor");
        const auto field = text.substr(offset, HASH_HEX);
        hashes[i] = hash_from_hex(std::string(field));
        if (hex(hashes[i]) != field) throw Error("noncanonical watch UTXO cursor");
    }
    const auto index_text = text.substr(fixed);
    const auto index = index_text == "0" ? 0 : positive_integer(index_text);
    if (index >= MAX_OUTPUTS || std::to_string(index) != index_text ||
        is_zero(hashes[1]) || is_zero(hashes[2]))
        throw Error("invalid watch UTXO cursor anchor or tip");
    return {hashes[0], hashes[1], {hashes[2], {hashes[3], static_cast<std::uint32_t>(index)}}};
}

std::string encode_utxo_cursor(const WatchUtxoCursor& cursor) {
    return "u1:" + hex(cursor.owner_set) + ':' + hex(cursor.tip) + ':' +
        hex(cursor.after.owner) + ':' + hex(cursor.after.point.txid) + ':' +
        std::to_string(cursor.after.point.index);
}

void print_amount(std::ostream& out, Amount amount) {
    out << '"' << format_amount(amount) << '"';
}

void print_header(std::ostream& out, const Hash& owner_set, const Hash& tip, std::uint64_t tip_height) {
    out << "{\"owner_set\":\"" << hex(owner_set) << "\",\"tip\":\"" << hex(tip)
        << "\",\"tip_height\":" << tip_height;
}

void print_amounts(std::ostream& out, Amount received, Amount spent) {
    out << ",\"received\":";
    print_amount(out, received);
    out << ",\"spent\":";
    print_amount(out, spent);
}

void print_balance(std::ostream& out, const Hash& owner_set, const WatchBalance& balance) {
    print_header(out, owner_set, balance.tip, balance.tip_height);
    out << ",\"confirmed\":";
    print_amount(out, balance.confirmed);
    out << ",\"mature_next_block\":";
    print_amount(out, balance.mature_next_block);
    out << "}\n";
}

void print_history(std::ostream& out, const Hash& owner_set, const HistoryPage& page) {
    print_header(out, owner_set, page.tip, page.tip_height);
    out << ",\"first_height\":" << page.first_height << ",\"next_height\":";
    if (page.next_height) {
        out << *page.next_height << ",\"cursor\":\""
            << encode_cursor(owner_set, page.tip, *page.next_height) << '"';
    } else {
        out << "null,\"cursor\":null";
    }
    out << ",\"entries\":[";
    bool first = true;
    for (const auto& entry : page.entries) {
        if (!first) out << ',';
        first = false;
        out << "{\"txid\":\"" << hex(entry.txid) << "\",\"block\":\"" << hex(entry.block)
            << "\",\"height\":" << entry.height << ",\"confirmations\":" << entry.confirmations
            << ",\"coinbase\":" << (entry.coinbase ? "true" : "false");
        print_amounts(out, entry.received, entry.spent);
        out << '}';
    }
    out << "]}\n";
}

void print_pending(std::ostream& out, const Hash& owner_set, const PendingHistory& history) {
    print_header(out, owner_set, history.tip, history.tip_height);
    out << ",\"entries\":[";
    bool first = true;
    for (const auto& entry : history.entries) {
        if (!first) out << ',';
        first = false;
        out << "{\"txid\":\"" << hex(entry.txid) << '"';
        print_amounts(out, entry.received, entry.spent);
        out << '}';
    }
    out << "]}\n";
}

void print_utxos(std::ostream& out, const WatchUtxoPage& page,
                 const std::optional<EconomicalPaymentPolicy>& policy) {
    print_header(out, page.owner_set, page.tip, page.tip_height);
    out << ",\"cursor\":";
    if (page.cursor) out << '"' << encode_utxo_cursor(*page.cursor) << '"';
    else out << "null";
    const auto costs = policy ? std::optional(wallet_fee_costs(*policy)) : std::nullopt;
    if (policy && costs) {
        out << ",\"rate_per_kb\":" << policy->rate_per_kb << ",\"future_rate_per_kb\":" << policy->future_rate_per_kb
            << ",\"input_cost\":";
        print_amount(out, costs->input_cost);
        out << ",\"dust_threshold\":";
        print_amount(out, costs->dust_threshold);
        out << ",\"minimum_change\":";
        print_amount(out, costs->minimum_change);
    }
    out << ",\"entries\":[";
    bool first = true;
    for (const auto& entry : page.entries) {
        if (!first) out << ',';
        first = false;
        out << "{\"txid\":\"" << hex(entry.key.point.txid) << "\",\"index\":" << entry.key.point.index
            << ",\"owner\":\"" << hex(entry.key.owner) << "\",\"amount\":";
        print_amount(out, entry.amount);
        out << ",\"height\":" << entry.height << ",\"coinbase\":" << (entry.coinbase ? "true" : "false")
            << ",\"mature_next_block\":" << (entry.mature_next_block ? "true" : "false")
            << ",\"reserved\":" << (entry.reserved ? "true" : "false");
        if (costs) {
            const auto economic = wallet_coin_economics(entry.amount, *costs);
            out << ",\"effective_value\":";
            print_amount(out, economic.effective_value);
            out << ",\"dust_at_future_rate\":" << (economic.dust_at_future_rate ? "true" : "false")
                << ",\"economical_now\":" << (economic.economical_now ? "true" : "false")
                << ",\"eligible_now\":" << (economic.economical_now && entry.mature_next_block && !entry.reserved
                    ? "true" : "false");
        }
        out << '}';
    }
    out << "]}\n";
}
} // namespace

bool is_watch_command(std::string_view command) noexcept {
    return command == "watch-balance" || command == "watch-history" || command == "watch-pending" ||
        command == "watch-utxos" || command == "watch-utxos-economical" || command == "watch-history-indexed";
}

void run_watch_command(const std::filesystem::path& directory, std::string_view command,
                       std::span<const std::string_view> args, std::ostream& output, bool rpc,
                       ConsensusParams params, const WatchNodeOptions& startup) {
    if (!is_watch_command(command)) throw Error("unknown watch command");
    const bool indexed = command == "watch-history-indexed";
    if (rpc && indexed) throw Error("indexed history requires direct access to the stopped node");
    std::optional<Cursor> cursor;
    std::optional<WatchUtxoCursor> utxo_cursor;
    std::optional<EconomicalPaymentPolicy> policy;
    const bool utxos = command == "watch-utxos" || command == "watch-utxos-economical";
    if (command == "watch-utxos-economical") {
        if (args.size() < 4) throw Error("watch-utxos-economical requires RATE FUTURE_RATE COUNT ADDRESS...");
        policy = EconomicalPaymentPolicy{unsigned_integer(args[0]), unsigned_integer(args[1]), MAX_MONEY, 0};
        (void)wallet_fee_costs(*policy);
        args = args.subspan(2);
    }
    std::uint64_t first_height = 0, count = 0;
    if (command == "watch-history" || indexed) {
        if (args.size() < 3 || args.size() > MAX_WATCH_OWNERS + 3)
            throw Error("watch-history requires FIRST COUNT ADDRESS... or --cursor TOKEN COUNT ADDRESS...");
        if (args.front() == "--cursor") {
            if (args.size() < 4) throw Error("watch-history cursor requires TOKEN COUNT ADDRESS...");
            cursor = parse_cursor(args[1]);
            first_height = cursor->next_height;
            args = args.subspan(2);
        } else {
            first_height = positive_integer(args.front());
            args = args.subspan(1);
        }
        count = positive_integer(args.front());
        if (count > MAX_HISTORY_BLOCKS) throw Error("watch history count must be in 1..16");
        args = args.subspan(1);
    } else if (utxos) {
        if (args.size() < 2 || args.size() > MAX_WATCH_OWNERS + 3)
            throw Error("watch-utxos requires COUNT ADDRESS... or --cursor TOKEN COUNT ADDRESS...");
        if (args.front() == "--cursor") {
            if (args.size() < 4) throw Error("watch-utxos cursor requires TOKEN COUNT ADDRESS...");
            utxo_cursor = parse_utxo_cursor(args[1]);
            args = args.subspan(2);
        }
        count = positive_integer(args.front());
        if (count > MAX_WATCH_UTXOS) throw Error("watch UTXO count must be in 1..128");
        args = args.subspan(1);
    }
    const auto owners = parse_owners(args, params.network);
    const auto owner_set = owners.commitment();
    if (cursor && cursor->owner_set != owner_set)
        throw Error("watch history cursor owner set changed; restart the scan");
    if (utxo_cursor && utxo_cursor->owner_set != owner_set)
        throw Error("watch UTXO cursor owner set changed; restart the scan");
    if (utxo_cursor && !owners.contains(utxo_cursor->after.owner))
        throw Error("invalid watch UTXO cursor anchor");

    std::ostringstream record;
    record.imbue(std::locale::classic());
    if (rpc) {
        const LocalRpcClient client(directory, params);
        if (command == "watch-balance") {
            print_balance(record, owner_set, client.watch_balance(owners));
        } else if (command == "watch-pending") {
            print_pending(record, owner_set, client.watch_pending(owners));
        } else if (utxos) {
            print_utxos(record, client.watch_utxos(owners, count, utxo_cursor), policy);
        } else {
            const auto tip = cursor ? std::optional<Hash>(cursor->tip) : std::nullopt;
            print_history(record, owner_set, client.watch_history(owners, first_height, count, tip).history);
        }
    } else {
        const Node node(directory, params, startup.mode, {}, unix_time, startup.anchor,
                        startup.disk_selected, startup.body_policy, startup.verified_restart);
        if (command == "watch-balance") {
            print_balance(record, owner_set, node.watch_balance(owners));
        } else if (command == "watch-pending") {
            print_pending(record, owner_set, node.pending_history(owners));
        } else if (utxos) {
            print_utxos(record, node.watch_utxos(owners, count, utxo_cursor), policy);
        } else if (indexed) {
            const auto tip = cursor ? std::optional<Hash>(cursor->tip) : std::nullopt;
            const auto height = node.chain().tip_header().height;
            if (tip && *tip != node.chain().tip()) throw Error("history tip changed; restart the scan");
            if (first_height > height && first_height - height != 1)
                throw Error("history starts beyond the selected tip");
            const WalletHistoryIndex history(node);
            print_history(record, owner_set, history.history(owners, first_height, count, tip).history);
        } else {
            const auto page = cursor
                ? watch_history(node, WatchHistoryCursor{owners, cursor->tip, first_height}, count)
                : watch_history(node, owners, first_height, count);
            print_history(record, owner_set, page.history);
        }
    }
    const auto text = record.str();
    output.write(text.data(), static_cast<std::streamsize>(text.size()));
    if (!output) throw Error("cannot write watch command result");
}
} // namespace cupid
