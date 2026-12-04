// Copyright (c) 2026 The CupidCoin developers. Distributed under the MIT license.
#include "cupid/node.hpp"
#include "block_body_alloc.hpp"

#include <sqlite3.h>
#include <algorithm>
#include <array>
#include <charconv>
#include <chrono>
#include <cstdio>
#include <filesystem>
#include <iomanip>
#include <iostream>
#include <limits>
#include <locale>
#include <optional>
#include <sstream>
#include <string_view>
#include <sys/stat.h>
#include <sys/utsname.h>

namespace {
using namespace cupid;
using Clock = std::chrono::steady_clock;
constexpr Amount FEE = 1000;
constexpr std::size_t INITIAL_BLOCKS = 2;
constexpr std::size_t MAX_REGULAR_BLOCKS = 16384;
constexpr std::size_t MAX_SPENDS = 16;
constexpr std::string_view MANIFEST_NAME = "block-body-bench.txt";
constexpr std::string_view MANIFEST_MAGIC = "CUPID-BLOCK-BODY-BENCH-1";
constexpr std::string_view GROWING_MANIFEST_MAGIC = "CUPID-BLOCK-BODY-BENCH-2";
constexpr std::string_view FULL_ANCHOR = "benchmark-full-anchor.txt";
constexpr std::string_view HALF_ANCHOR = "benchmark-half-anchor.txt";

void require(bool condition, const char* message) {
    if (!condition) throw Error(message);
}

std::uint64_t number(std::string_view input, std::uint64_t low, std::uint64_t high) {
    std::uint64_t value = 0;
    const auto parsed = std::from_chars(input.data(), input.data() + input.size(), value);
    require(!input.empty() && parsed.ec == std::errc{} && parsed.ptr == input.data() + input.size() &&
            value >= low && value <= high, "invalid benchmark integer");
    return value;
}

struct Options {
    std::string mode;
    std::filesystem::path directory;
    std::size_t blocks = 256;
    std::size_t spends = 8;
    bool growing = false;
    std::string revision = "unspecified";
    std::string source_sha256 = "unspecified";
    bool preparing() const { return mode == "prepare" || mode == "prepare-authenticated"; }
};

Options options(int argc, char** argv) {
    Options result;
    bool shape_option = false;
    std::set<std::string_view> seen;
    for (int i = 1; i < argc; ++i) {
        const std::string_view name(argv[i]);
        require(seen.insert(name).second, "duplicate benchmark option");
        require(++i < argc, "missing benchmark option value");
        const std::string_view value(argv[i]);
        if (name == "--mode") result.mode = value;
        else if (name == "--directory") {
            require(!value.empty(), "empty benchmark directory");
            result.directory = value;
        } else if (name == "--blocks") {
            result.blocks = static_cast<std::size_t>(number(value, 1, MAX_REGULAR_BLOCKS));
            shape_option = true;
        } else if (name == "--spends") {
            result.spends = static_cast<std::size_t>(number(value, 1, MAX_SPENDS));
            shape_option = true;
        } else if (name == "--grow-state") {
            result.growing = number(value, 0, 1) != 0;
            shape_option = true;
        } else if (name == "--source-revision") {
            require(!value.empty() && value.size() <= 128, "invalid source revision label");
            result.revision = value;
        } else if (name == "--source-sha256") {
            require(value.size() == 64 && value.find_first_not_of("0123456789abcdefABCDEF") == value.npos,
                    "invalid benchmark source SHA-256");
            result.source_sha256 = value;
        } else throw Error("unknown benchmark option");
    }
    require(!result.directory.empty(), "--directory is required");
    require(result.preparing() || result.mode == "open" || result.mode == "verify" ||
            result.mode == "open-anchored" || result.mode == "open-half-anchor" ||
            result.mode == "open-disk-selected" || result.mode == "open-disk-selected-anchor" ||
            result.mode == "open-indexed-metadata" || result.mode == "open-indexed-metadata-anchor" ||
            result.mode == "reindex" || result.mode == "retain-control", "invalid or missing --mode");
    require(!shape_option || result.preparing(), "shape options are only valid for preparation");
    return result;
}

ConsensusParams parameters() {
    ConsensusParams result;
    result.coinbase_maturity = 2;
    return result;
}

std::size_t normal_body_bytes(std::size_t spends, bool growing = false) {
    // Header/count/empty coinbase use 181 bytes. Each normal transaction is a
    // 5,424-byte one-input/one-output payment plus its four-byte block framing.
    return 181 + spends * (5428 + (growing ? 58 : 0));
}

Hash extend_digest(const Hash& previous, const Hash& next, std::string_view domain) {
    std::array<Byte, 96> bytes{};
    std::copy(previous.begin(), previous.end(), bytes.begin());
    std::copy(next.begin(), next.end(), bytes.begin() + 48);
    return tagged_hash(domain, bytes);
}

Hash history_digest(const Chain& chain) {
    Hash result{};
    for (const auto& id : chain.ledger().transaction_ids)
        result = extend_digest(result, id, "CupidCoin/benchmark-history/v1");
    return result;
}

Hash body_digest(const Chain& chain) {
    Hash result{};
    chain.visit_arrivals([&](const Hash& id) {
        result = extend_digest(result, chain.entry(id).body_hash, "CupidCoin/benchmark-bodies/v1");
    });
    return result;
}

struct Fixture {
    std::size_t blocks = 0;
    std::size_t spends = 0;
    std::size_t body_bytes = 0;
    bool growing = false;
    Hash tip{};
    Work work{};
    Hash coin_txid{};
    Amount coin_amount = 0;
    Hash owner{};
    std::size_t history_count = 0;
    Hash history_hash{};
    Hash coins_hash{};
    Hash bodies_hash{};
    Hash manifest_hash{};
    std::size_t live_coins() const { return 1 + (growing ? blocks * spends : 0); }
};

Hash extend_coin_digest(const Hash& previous, const OutPoint& point, const Coin& coin) {
    Bytes bytes;
    bytes.reserve(48 + 52 + 67);
    bytes.insert(bytes.end(), previous.begin(), previous.end());
    bytes.insert(bytes.end(), point.txid.begin(), point.txid.end());
    const auto integer = [&](std::uint64_t value, unsigned width) {
        for (unsigned i = 0; i < width; ++i)
            bytes.push_back(static_cast<Byte>(value >> (8 * i)));
    };
    integer(point.index, 4);
    integer(coin.output.amount, 8);
    integer(coin.output.scheme, 2);
    bytes.insert(bytes.end(), coin.output.owner.begin(), coin.output.owner.end());
    integer(coin.height, 8);
    integer(coin.coinbase ? 1 : 0, 1);
    return tagged_hash("CupidCoin/benchmark-coins/v1", bytes);
}

void check_state(const Node& node, const Fixture& expected) {
    const auto& chain = node.chain();
    require(node.pending().empty(), "fixture unexpectedly has pending transactions");
    require(chain.tip() == expected.tip && chain.work() == expected.work,
            "tip or cumulative work differs from prepared fixture");
    require(chain.tip_header().height == expected.blocks + INITIAL_BLOCKS &&
            chain.arrival_count() == expected.blocks + INITIAL_BLOCKS,
            "fixture block count changed");
    Hash coins{};
    std::size_t seen_coins = 0;
    const auto check_coin = [&](const OutPoint& point, const Coin& coin) {
        if (point == OutPoint{expected.coin_txid, 0}) {
            require(!coin.coinbase &&
                coin.height == expected.blocks + INITIAL_BLOCKS &&
                coin.output == TxOutput{expected.coin_amount, ML_DSA_65, expected.owner},
                "fixture's final UTXO changed");
        } else {
            require(expected.growing && point.index == 1 && !coin.coinbase &&
                    coin.height > INITIAL_BLOCKS && coin.height <= expected.blocks + INITIAL_BLOCKS &&
                    coin.output == TxOutput{1, ML_DSA_65, expected.owner},
                    "fixture's retained output changed");
        }
        if (expected.growing) coins = extend_coin_digest(coins, point, coin);
        ++seen_coins;
    };
    Hash history{};
    require(chain.selected_counts() == SelectedStateCounts{expected.live_coins(), expected.history_count},
            "fixture selected counts changed");
    if (chain.disk_selected()) {
        const auto counts = node.visit_selected_state(check_coin, [&](const Hash& id) {
            history = extend_digest(history, id, "CupidCoin/benchmark-history/v1");
        });
        require(counts == chain.selected_counts(), "streamed fixture cardinalities changed");
    } else {
        for (const auto& [point, coin] : chain.ledger().coins) check_coin(point, coin);
        history = history_digest(chain);
    }
    require(history == expected.history_hash && body_digest(chain) == expected.bodies_hash,
            "fixture history or stored-body commitments changed");
    require(seen_coins == expected.live_coins() && (!expected.growing || coins == expected.coins_hash),
            "fixture live-state commitment changed");
    chain.visit_arrivals([&](const Hash& id) {
        require(!chain.entry(id).has_resident_delta() && chain.entry(id).undo_hash().has_value(),
                "persistent entry retains decoded undo or lacks its commitment");
    });
}

std::string manifest_text(const Fixture& fixture) {
    std::ostringstream out;
    out.imbue(std::locale::classic());
    out << (fixture.growing ? GROWING_MANIFEST_MAGIC : MANIFEST_MAGIC) << '\n'
        << "blocks " << fixture.blocks << '\n'
        << "spends " << fixture.spends << '\n'
        << "body_bytes " << fixture.body_bytes << '\n'
        << "tip " << hex(fixture.tip) << '\n'
        << "work " << hex(fixture.work) << '\n'
        << "coin_txid " << hex(fixture.coin_txid) << '\n'
        << "coin_amount " << fixture.coin_amount << '\n'
        << "owner " << hex(fixture.owner) << '\n'
        << "history_count " << fixture.history_count << '\n'
        << "history_hash " << hex(fixture.history_hash) << '\n'
        << "bodies_hash " << hex(fixture.bodies_hash) << '\n';
    if (fixture.growing) out << "coins_hash " << hex(fixture.coins_hash) << '\n';
    return out.str();
}

Fixture read_manifest(const std::filesystem::path& directory) {
    const auto bytes = read_file(directory / MANIFEST_NAME, 4096);
    std::istringstream input(std::string(bytes.begin(), bytes.end()));
    input.imbue(std::locale::classic());
    std::string token;
    require(static_cast<bool>(input >> token) && (token == MANIFEST_MAGIC || token == GROWING_MANIFEST_MAGIC),
            "invalid fixture manifest");
    const bool growing = token == GROWING_MANIFEST_MAGIC;
    const auto field = [&](std::string_view name) {
        std::string key, value;
        require(static_cast<bool>(input >> key >> value) && key == name, "missing or reordered fixture field");
        return value;
    };
    Fixture result;
    result.growing = growing;
    result.blocks = static_cast<std::size_t>(number(field("blocks"), 1, MAX_REGULAR_BLOCKS));
    result.spends = static_cast<std::size_t>(number(field("spends"), 1, MAX_SPENDS));
    result.body_bytes = static_cast<std::size_t>(number(field("body_bytes"), 1, MAX_BLOCK_BYTES));
    require(result.body_bytes == normal_body_bytes(result.spends, growing), "fixture body-size formula changed");
    result.tip = hash_from_hex(field("tip"));
    const auto work = unhex(field("work"));
    require(work.size() == result.work.size(), "invalid fixture cumulative work");
    std::copy(work.begin(), work.end(), result.work.begin());
    result.coin_txid = hash_from_hex(field("coin_txid"));
    result.coin_amount = number(field("coin_amount"), 1, MAX_MONEY);
    result.owner = hash_from_hex(field("owner"));
    result.history_count = static_cast<std::size_t>(number(field("history_count"), 1,
                                                          MAX_REGULAR_BLOCKS * (MAX_SPENDS + 1) + INITIAL_BLOCKS));
    require(result.history_count == INITIAL_BLOCKS + result.blocks * (result.spends + 1),
            "fixture history count is inconsistent");
    const auto fees = static_cast<Amount>(result.blocks * result.spends) * (FEE + (growing ? 1 : 0));
    const auto initial = subsidy(1, parameters());
    require(fees < initial && result.coin_amount == initial - fees,
            "fixture final amount is inconsistent");
    result.history_hash = hash_from_hex(field("history_hash"));
    result.bodies_hash = hash_from_hex(field("bodies_hash"));
    if (growing) result.coins_hash = hash_from_hex(field("coins_hash"));
    require(!(input >> token), "unexpected trailing fixture field");
    result.manifest_hash = tagged_hash("CupidCoin/benchmark-manifest/v1", bytes);
    return result;
}

Block next_block(const Node& node, std::uint64_t height) {
    Block block;
    block.header.network = node.chain().params().network;
    block.header.previous = node.chain().tip();
    block.header.height = height;
    block.header.timestamp = node.chain().params().genesis_timestamp + 100'000 + height;
    block.header.bits = required_bits(node.chain().validation_ancestry(node.chain().tip()), node.chain().params());
    Transaction reward;
    reward.network = block.header.network;
    reward.coinbase = true;
    reward.coinbase_height = height;
    block.transactions.push_back(std::move(reward));
    return block;
}

void accept(Node& node, Block& block) {
    block.header.merkle = merkle_root(block.transactions);
    mine_header(block.header, node.chain().params());
    const auto change = node.accept_block(block, block.header.timestamp);
    require(change.added && change.tip_changed, "fixture block did not extend the chain");
}

void save_benchmark_anchor(const std::filesystem::path& path, const RestartAnchor& anchor) {
    // Disposable benchmark fixtures may retain their own trusted tokens. Real
    // operators must keep anchors independently of the database being checked.
    const auto text = std::to_string(anchor.blocks) + ':' + hex(anchor.digest);
    write_file_new(path, Bytes(text.begin(), text.end()));
}

RestartAnchor load_benchmark_anchor(const std::filesystem::path& path) {
    const auto bytes = read_file(path, 128);
    const std::string text(bytes.begin(), bytes.end());
    const auto colon = text.find(':');
    require(colon != std::string::npos && text.size() - colon - 1 == 96, "bad benchmark anchor");
    return {number(std::string_view(text).substr(0, colon), 0, MAX_REGULAR_BLOCKS + INITIAL_BLOCKS),
            hash_from_hex(text.substr(colon + 1))};
}

Fixture prepare(const Options& config) {
    // Refuse an existing path. A failed preparation is left for inspection, and
    // no existing database, key or directory is overwritten or removed.
    require(::mkdir(config.directory.c_str(), 0700) == 0, "prepare requires a new directory with an existing parent");
    const auto key = KeyPair::generate();
    const auto public_key = key.public_key();
    const auto owner = key.owner();
    Fixture fixture;
    fixture.blocks = config.blocks;
    fixture.spends = config.spends;
    fixture.growing = config.growing;
    fixture.body_bytes = normal_body_bytes(config.spends, config.growing);
    fixture.owner = owner;
    fixture.history_count = INITIAL_BLOCKS + fixture.blocks * (fixture.spends + 1);
    const auto params = parameters();
    OutPoint previous;
    TxOutput previous_output{subsidy(1, params), ML_DSA_65, owner};
    std::map<OutPoint, Coin> retained;
    {
        const bool authenticated = config.mode == "prepare-authenticated";
        Node node(config.directory, params, authenticated ? ChainstateMode::persistent_branches : ChainstateMode::normal);
        {
            auto funding = next_block(node, 1);
            funding.transactions.front().outputs.push_back(previous_output);
            previous = {transaction_id(funding.transactions.front()), 0};
            accept(node, funding);
        }
        {
            auto waiting = next_block(node, 2);
            accept(node, waiting);
        }
        for (std::size_t index = 0; index < fixture.blocks; ++index) {
            auto block = next_block(node, index + INITIAL_BLOCKS + 1);
            for (std::size_t spend = 0; spend < fixture.spends; ++spend) {
                const auto retained_amount = config.growing ? Amount{1} : Amount{0};
                require(previous_output.amount > FEE + retained_amount, "fixture funding exhausted");
                Transaction tx;
                tx.network = params.network;
                tx.inputs.push_back({previous, 0xffffffffU, public_key, {}});
                tx.outputs.push_back({previous_output.amount - FEE - retained_amount, ML_DSA_65, owner});
                if (config.growing) tx.outputs.push_back({retained_amount, ML_DSA_65, owner});
                tx.inputs.front().signature = key.sign(signing_message(tx, 0, {previous_output}));
                previous = {transaction_id(tx), 0};
                if (config.growing)
                    require(retained.emplace(OutPoint{previous.txid, 1},
                                Coin{tx.outputs.back(), block.header.height, false}).second,
                            "duplicate generated retained output");
                previous_output = tx.outputs.front();
                block.transactions.push_back(std::move(tx));
            }
            require(encode_block(block).size() == fixture.body_bytes, "normal fixture block shape changed");
            accept(node, block);
            const auto undo = node.chain().delta(node.chain().tip());
            const auto& delta = *undo;
            require(delta.spent.size() == 1 &&
                    delta.created.size() == 1 + (config.growing ? config.spends : 0) &&
                    delta.transaction_ids.size() == fixture.spends + 1,
                    "fixture did not produce the expected sparse delta");
            if (authenticated && index + 1 == (fixture.blocks + 1) / 2)
                save_benchmark_anchor(config.directory / HALF_ANCHOR, node.restart_anchor());
        }
        fixture.tip = node.chain().tip();
        fixture.work = node.chain().work();
        fixture.coin_txid = previous.txid;
        fixture.coin_amount = previous_output.amount;
        if (config.growing) {
            require(retained.emplace(previous, Coin{previous_output, node.chain().tip_header().height, false}).second,
                    "duplicate generated final output");
            for (const auto& [point, coin] : retained)
                fixture.coins_hash = extend_coin_digest(fixture.coins_hash, point, coin);
        }
        fixture.history_hash = history_digest(node.chain());
        fixture.bodies_hash = body_digest(node.chain());
        check_state(node, fixture);
        if (authenticated) save_benchmark_anchor(config.directory / FULL_ANCHOR, node.restart_anchor());
    }
    const auto text = manifest_text(fixture);
    const Bytes bytes(text.begin(), text.end());
    write_file_new(config.directory / MANIFEST_NAME, bytes);
    fixture.manifest_hash = tagged_hash("CupidCoin/benchmark-manifest/v1", bytes);
    return fixture;
}

struct ProcessMemory {
    bool rss_available = false;
    bool highwater_available = false;
    std::uint64_t rss_bytes = 0;
    std::uint64_t anonymous_bytes = 0;
    std::uint64_t process_highwater_bytes = 0;
};

struct ProcessIo {
    std::optional<std::uint64_t> read_bytes, write_bytes, cancelled_write_bytes;
};

ProcessIo process_io() {
    ProcessIo result;
#ifdef __linux__
    if (auto* file = std::fopen("/proc/self/io", "r")) {
        char line[256];
        while (std::fgets(line, sizeof(line), file) != nullptr) {
            unsigned long long bytes = 0;
            if (std::sscanf(line, "read_bytes: %llu", &bytes) == 1)
                result.read_bytes = bytes;
            else if (std::sscanf(line, "write_bytes: %llu", &bytes) == 1)
                result.write_bytes = bytes;
            else if (std::sscanf(line, "cancelled_write_bytes: %llu", &bytes) == 1)
                result.cancelled_write_bytes = bytes;
        }
        std::fclose(file);
    }
#endif
    return result;
}

ProcessMemory process_memory() {
    ProcessMemory result;
#ifdef __linux__
    if (auto* file = std::fopen("/proc/self/smaps_rollup", "r")) {
        char line[256];
        while (std::fgets(line, sizeof(line), file) != nullptr) {
            char name[40]{};
            unsigned long long kib = 0;
            if (std::sscanf(line, "%39s %llu kB", name, &kib) != 2 ||
                kib > std::numeric_limits<std::uint64_t>::max() / 1024) continue;
            if (std::string_view(name) == "Rss:") {
                result.rss_bytes = static_cast<std::uint64_t>(kib) * 1024;
                result.rss_available = true;
            } else if (std::string_view(name) == "Anonymous:") {
                result.anonymous_bytes = static_cast<std::uint64_t>(kib) * 1024;
            }
        }
        std::fclose(file);
    }
    if (auto* file = std::fopen("/proc/self/status", "r")) {
        char line[256];
        while (std::fgets(line, sizeof(line), file) != nullptr) {
            unsigned long long kib = 0;
            if (std::sscanf(line, "VmHWM: %llu kB", &kib) == 1 &&
                kib <= std::numeric_limits<std::uint64_t>::max() / 1024) {
                result.process_highwater_bytes = static_cast<std::uint64_t>(kib) * 1024;
                result.highwater_available = true;
            }
        }
        std::fclose(file);
    }
#endif
    return result;
}

struct Phase {
    std::string_view name;
    double milliseconds = 0;
    block_body_alloc::Snapshot before{};
    block_body_alloc::Snapshot after{};
    sqlite3_int64 sqlite_before = 0;
    sqlite3_int64 sqlite_after = 0;
    sqlite3_int64 sqlite_peak = 0;
    ProcessMemory process_before;
    ProcessMemory process_after;
    ProcessIo io_before, io_after;
};

template<class Operation> Phase observe(std::string_view name, Operation&& operation) {
    Phase result;
    result.name = name;
    result.process_before = process_memory();
    result.io_before = process_io();
    result.sqlite_before = sqlite3_memory_used();
    sqlite3_memory_highwater(1);
    block_body_alloc::reset_peaks();
    result.before = block_body_alloc::snapshot();
    const auto start = Clock::now();
    operation();
    const auto end = Clock::now();
    result.after = block_body_alloc::snapshot();
    result.sqlite_after = sqlite3_memory_used();
    result.sqlite_peak = sqlite3_memory_highwater(0);
    result.milliseconds = std::chrono::duration<double, std::milli>(end - start).count();
    // Process-statistics reads and post-operation state checks follow the timer
    // and allocation snapshot. The positive control includes body-shape checks.
    // No RSS result identifies C++ object ownership.
    result.process_after = process_memory();
    result.io_after = process_io();
    return result;
}

void check_observer() {
    if constexpr (block_body_alloc::enabled) {
        const auto before = block_body_alloc::snapshot();
        auto* scalar = ::operator new(7);
        auto* array = ::operator new[](11);
        auto* aligned = ::operator new(64, std::align_val_t{64});
        auto* zero = ::operator new(0, std::nothrow);
        const auto during = block_body_alloc::snapshot();
        const auto alignment_ok = reinterpret_cast<std::uintptr_t>(aligned) % 64 == 0;
        const auto zero_ok = zero != nullptr;
        ::operator delete(scalar);
        ::operator delete[](array);
        ::operator delete(aligned, std::align_val_t{64});
        ::operator delete(zero, std::nothrow);
        const auto after = block_body_alloc::snapshot();
        require(zero_ok && alignment_ok &&
                during[0].live_calls == before[0].live_calls + 4 &&
                during[0].live_bytes == before[0].live_bytes + 82 &&
                after[0].live_calls == before[0].live_calls && after[0].live_bytes == before[0].live_bytes,
                "C++ allocation observer self-check failed");
    }
}

bool streamed(const Phase& phase, const Fixture& fixture) {
    if constexpr (!block_body_alloc::enabled) return true;
    // Allow a few simultaneous copies of one record, but reject accumulation of
    // historical bodies. This is a diagnostic for this controlled fixed shape,
    // not a universal bound on application allocations or object types.
    const std::array<std::uint64_t, 4> allowance{0, 4 * fixture.spends, 4 * fixture.spends, 4};
    for (std::size_t i = 1; i < allowance.size(); ++i) {
        if (phase.after[i].live_calls != phase.before[i].live_calls ||
            phase.after[i].live_bytes != phase.before[i].live_bytes ||
            phase.after[i].peak_calls > phase.before[i].live_calls + allowance[i]) return false;
    }
    return true;
}

struct RetainedBody {
    Block block;
    Bytes bytes;
};

bool control_observed(const Phase& held, const Phase& released, const Fixture& fixture) {
    if constexpr (!block_body_alloc::enabled) return true;
    const auto signatures = static_cast<std::uint64_t>(fixture.blocks * fixture.spends);
    const std::array<std::uint64_t, 4> counts{0, signatures, signatures, fixture.blocks};
    for (std::size_t i = 1; i < counts.size(); ++i) {
        if (held.after[i].live_calls != held.before[i].live_calls + counts[i] ||
            released.after[i].live_calls != held.before[i].live_calls ||
            released.after[i].live_bytes != held.before[i].live_bytes) return false;
    }
    return true;
}

void json_string(std::ostream& out, std::string_view value) {
    static constexpr char digits[] = "0123456789abcdef";
    out << '"';
    for (const auto ch : value) {
        const auto c = static_cast<unsigned char>(ch);
        if (ch == '"' || ch == '\\') out << '\\' << ch;
        else if (c < 0x20) out << "\\u00" << digits[c >> 4] << digits[c & 15];
        else out << ch;
    }
    out << '"';
}

void memory_json(const ProcessMemory& value) {
    std::cout << "{\"rss_bytes\":";
    if (value.rss_available) std::cout << value.rss_bytes;
    else std::cout << "null";
    std::cout << ",\"anonymous_bytes\":";
    if (value.rss_available) std::cout << value.anonymous_bytes;
    else std::cout << "null";
    std::cout << ",\"process_lifetime_peak_rss_bytes\":";
    if (value.highwater_available) std::cout << value.process_highwater_bytes;
    else std::cout << "null";
    std::cout << '}';
}

void phase_json(const Phase& phase, const Fixture& fixture) {
    std::cout << "{\"name\":";
    json_string(std::cout, phase.name);
    std::cout << ",\"milliseconds\":" << phase.milliseconds
              << ",\"sqlite_bytes_before\":" << phase.sqlite_before
              << ",\"sqlite_bytes_after\":" << phase.sqlite_after
              << ",\"sqlite_peak_bytes_during_phase\":" << phase.sqlite_peak
              << ",\"cpp_allocations\":";
    if constexpr (block_body_alloc::enabled) {
        const std::array<std::size_t, 4> sizes{0, PUBLIC_KEY_BYTES, SIGNATURE_BYTES, fixture.body_bytes};
        std::cout << '[';
        for (std::size_t i = 0; i < sizes.size(); ++i) {
            if (i != 0) std::cout << ',';
            const auto& before = phase.before[i];
            const auto& after = phase.after[i];
            std::cout << "{\"requested_size_filter\":";
            if (i == 0) std::cout << "null";
            else std::cout << sizes[i];
            std::cout << ",\"live_calls_before\":" << before.live_calls
                      << ",\"live_calls_after\":" << after.live_calls
                      << ",\"peak_live_calls\":" << after.peak_calls
                      << ",\"live_bytes_before\":" << before.live_bytes
                      << ",\"live_bytes_after\":" << after.live_bytes
                      << ",\"peak_live_bytes\":" << after.peak_bytes
                      << ",\"allocated_calls\":" << after.allocation_calls - before.allocation_calls
                      << ",\"requested_bytes\":" << after.requested_bytes - before.requested_bytes << '}';
        }
        std::cout << ']';
    } else std::cout << "null";
    std::cout << ",\"process_memory_before\":";
    memory_json(phase.process_before);
    std::cout << ",\"process_memory_after\":";
    memory_json(phase.process_after);
    const auto io_delta = [&](std::string_view name, std::optional<std::uint64_t> before,
                              std::optional<std::uint64_t> after) {
        std::cout << ",\"" << name << "\":";
        if (before && after && *after >= *before) std::cout << *after - *before;
        else std::cout << "null";
    };
    io_delta("kernel_read_bytes", phase.io_before.read_bytes, phase.io_after.read_bytes);
    io_delta("kernel_write_bytes", phase.io_before.write_bytes, phase.io_after.write_bytes);
    io_delta("kernel_cancelled_write_bytes", phase.io_before.cancelled_write_bytes,
             phase.io_after.cancelled_write_bytes);
    std::cout << '}';
}

void report(const Options& config, const Fixture& fixture, std::span<const Phase> phases,
            bool streaming_ok, bool control_ok) {
    struct utsname system{};
    const bool have_system = ::uname(&system) == 0;
    std::cout.imbue(std::locale::classic());
    std::cout << std::fixed << std::setprecision(3)
              << "{\n  \"benchmark\":\"block_body_residency_v1\",\n  \"mode\":";
    json_string(std::cout, config.mode);
    std::cout << ",\n  \"source_revision\":";
    json_string(std::cout, config.revision);
    std::cout << ",\n  \"benchmark_source_sha256\":";
    json_string(std::cout, config.source_sha256);
    std::cout << ",\n  \"compiler\":";
    json_string(std::cout, __VERSION__);
    std::cout << ",\n  \"build_type\":";
    json_string(std::cout, CUPID_BENCH_BUILD_TYPE);
    std::cout << ",\n  \"sanitizers\":" << (CUPID_BENCH_SANITIZERS ? "true" : "false")
              << ",\n  \"allocation_observation\":" << (block_body_alloc::enabled ? "true" : "false")
              << ",\n  \"openssl\":";
    json_string(std::cout, crypto_version());
    std::cout << ",\n  \"sqlite\":";
    json_string(std::cout, sqlite3_libversion());
    std::cout << ",\n  \"system\":";
    json_string(std::cout, have_system ? std::string(system.sysname) + " " + system.release + " " + system.machine
                                     : "unavailable");
    std::cout << ",\n  \"fixture\":{\"regular_blocks\":" << fixture.blocks
              << ",\"initial_blocks\":" << INITIAL_BLOCKS
              << ",\"spends_per_regular_block\":" << fixture.spends
              << ",\"signatures\":" << fixture.blocks * fixture.spends
              << ",\"regular_body_bytes\":" << fixture.body_bytes
              << ",\"regular_witness_payload_bytes\":" << fixture.spends * (PUBLIC_KEY_BYTES + SIGNATURE_BYTES)
              << ",\"all_non_genesis_encoded_bytes\":" << 239 + 181 + fixture.blocks * fixture.body_bytes
              << ",\"live_utxos\":" << fixture.live_coins()
              << ",\"growing_live_state\":" << (fixture.growing ? "true" : "false")
              << ",\"transaction_history_entries\":" << fixture.history_count
              << ",\"regular_delta_spent_coins\":1,\"regular_delta_created_coins\":" << 1 + (fixture.growing ? fixture.spends : 0)
              << ",\"manifest_sha3_commitment\":";
    json_string(std::cout, hex(fixture.manifest_hash));
    std::cout << ",\"tip\":";
    json_string(std::cout, hex(fixture.tip));
    std::cout << ",\"work\":";
    json_string(std::cout, hex(fixture.work));
    std::cout << "},\n  \"checkpointed_database_bytes\":" << std::filesystem::file_size(config.directory / "chainstate.sqlite")
              << ",\n  \"state_checks_passed\":true,\n  \"streaming_size_class_check\":";
    if (block_body_alloc::enabled && !config.preparing())
        std::cout << (streaming_ok ? "true" : "false");
    else std::cout << "null";
    std::cout << ",\n  \"positive_control_check\":";
    if (block_body_alloc::enabled && config.mode == "retain-control")
        std::cout << (control_ok ? "true" : "false");
    else std::cout << "null";
    std::cout << ",\n  \"phases\":[";
    for (std::size_t i = 0; i < phases.size(); ++i) {
        if (i != 0) std::cout << ',';
        phase_json(phases[i], fixture);
    }
    std::cout << "],\n  \"limits\":["
              << "\"Each invocation is one sample. Prepare is separate from measured operations; invoke each mode in a fresh process.\","
              << "\"C++ request-size classes are not object-type identities. C malloc, SQLite and OpenSSL allocations bypass the C++ observer.\","
              << "\"The allocation executable adds a header and alignment padding to each C++ allocation. Its RSS and timings include that overhead; use the ordinary executable for uninstrumented process observations.\","
              << "\"SQLite counters measure SQLite allocator use, including its own overhead, but not underlying allocator overhead. Memory statistics were explicitly enabled before initialization.\","
              << "\"Linux process figures include allocator retention, stacks, mappings and caches. Current RSS uses smaps_rollup; the separate VmHWM counter is approximate, spans this entire process and can be lower than that snapshot. It is not a measured upper bound.\","
              << "\"Linux /proc/self/io deltas count process-attributed storage I/O, including scratch and journal files where accounted. They are not device-level write amplification and may omit or defer filesystem writeback.\","
              << "\"Persistent block entries retain undo commitments and item counts. Reference metadata and resident selected state grow with history. Indexed metadata uses three authenticated temporary indexes with a fixed requested page cache; disk-selected mode streams history and live state. Explicit verify/reindex still build resident validation state.\","
              << "\"Ordinary cached startup scans historical bodies; resident startup reconstructs selected state from undo, while disk-selected startup independently derives and streams authenticated state. Anchored startup authenticates prefix metadata and validates the suffix. OS caches are uncontrolled. This is not a total-memory bound or node throughput result.\","
              << "\"Deep reorganizations, pending transactions, peers, adversarial forks and production mining difficulty are outside this workload.\"]\n}\n";
}
} // namespace

/** Use separate processes to distinguish setup, constructor peaks, retained
 * allocations and recovery work on the same valid, signed SQLite fixture.
 */
int main(int argc, char** argv) {
    try {
        if (argc == 2 && std::string_view(argv[1]) == "--help") {
            std::cout << "block_body_bench --mode prepare|prepare-authenticated|open|open-anchored|open-half-anchor|open-disk-selected|open-disk-selected-anchor|open-indexed-metadata|open-indexed-metadata-anchor|verify|reindex|retain-control --directory PATH\n"
                         "  prepare requires a new directory; optional --blocks 1..16384 --spends 1..16 --grow-state 0|1\n"
                         "  optional --source-revision LABEL --source-sha256 HEX\n"
                         "  block_body_alloc_bench adds live C++ request-size observations.\n";
            return 0;
        }
        check_observer();
        const auto config = options(argc, argv);
        require(sqlite3_config(SQLITE_CONFIG_MEMSTATUS, 1) == SQLITE_OK,
                "cannot enable SQLite allocation statistics before initialization");
        require(sqlite3_initialize() == SQLITE_OK, "cannot initialize SQLite");
        require_crypto();
        if (config.preparing()) {
            Fixture fixture;
            const auto phase = observe("prepare_fixture", [&] { fixture = prepare(config); });
            report(config, fixture, std::span(&phase, 1), true, true);
            return 0;
        }
        const auto fixture = read_manifest(config.directory);
        block_body_alloc::set_body_size(fixture.body_bytes);
        std::optional<Node> node;
        std::array<Phase, 4> phases{};
        std::size_t phase_count = 0;
        const auto reindex = config.mode == "reindex";
        const bool indexed_metadata = config.mode == "open-indexed-metadata" || config.mode == "open-indexed-metadata-anchor";
        const bool disk_selected = indexed_metadata || config.mode == "open-disk-selected" || config.mode == "open-disk-selected-anchor";
        std::optional<RestartAnchor> anchor;
        if (config.mode == "open-anchored" || config.mode == "open-half-anchor" ||
            config.mode == "open-disk-selected-anchor" || config.mode == "open-indexed-metadata-anchor")
            anchor = load_benchmark_anchor(config.directory / (config.mode == "open-half-anchor" ? HALF_ANCHOR : FULL_ANCHOR));
        phases[phase_count++] = observe(reindex ? "reindex_constructor" : anchor ? "anchored_constructor" : "cached_constructor", [&] {
            node.emplace(config.directory, parameters(), reindex ? ChainstateMode::reindex :
                         indexed_metadata ? ChainstateMode::indexed_metadata : ChainstateMode::normal,
                         MempoolLimits{}, unix_time, anchor, disk_selected);
        });
        require(reindex ? (!node->loaded_chainstate() && node->replayed_blocks() == fixture.blocks + INITIAL_BLOCKS)
                        : (node->loaded_chainstate() && node->replayed_blocks() == 0),
                "constructor did not use the requested recovery path");
        require(node->chain().indexed_metadata() == indexed_metadata && node->chain().disk_selected() == disk_selected,
                "constructor did not use the requested metadata and selected-state representation");
        if (anchor) {
            const auto report = node->startup_storage_report();
            require(report && report->anchored_blocks == anchor->blocks &&
                    report->branch_roots_verified == fixture.blocks + INITIAL_BLOCKS - anchor->blocks,
                    "anchored startup did not validate the expected suffix");
        }
        check_state(*node, fixture);
        bool streaming_ok = streamed(phases[0], fixture);
        bool control_ok = true;
        if (config.mode == "verify") {
            phases[phase_count++] = observe("full_verify", [&] { node->verify(); });
            streaming_ok = streaming_ok && streamed(phases[phase_count - 1], fixture);
            check_state(*node, fixture);
        } else if (config.mode == "retain-control") {
            std::optional<std::vector<RetainedBody>> retained;
            phases[phase_count++] = observe("retain_owned_body_copies", [&] {
                retained.emplace();
                retained->reserve(fixture.blocks);
                for (std::size_t i = 0; i < fixture.blocks; ++i) {
                    auto block = node->block(node->chain().active_id(i + INITIAL_BLOCKS + 1));
                    const auto encoded = encode_block(block);
                    require(encoded.size() == fixture.body_bytes, "positive-control body shape changed");
                    // The range constructor requests exactly the canonical size.
                    // The growable encoder buffer may have a larger capacity.
                    retained->push_back({std::move(block), Bytes(encoded.begin(), encoded.end())});
                }
            });
            phases[phase_count++] = observe("release_owned_body_copies", [&] { retained.reset(); });
            control_ok = control_observed(phases[1], phases[2], fixture);
            check_state(*node, fixture);
        }
        phases[phase_count++] = observe("close_node", [&] { node.reset(); });
        report(config, fixture, std::span<const Phase>(phases).first(phase_count), streaming_ok, control_ok);
        return streaming_ok && control_ok ? 0 : 1;
    } catch (const std::exception& error) {
        std::cerr << "block_body_bench: " << error.what() << '\n';
        return 1;
    }
}
