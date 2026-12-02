// Copyright (c) 2026 The CupidCoin developers. Distributed under the MIT license.
#include "cupid/consensus.hpp"
#include "cupid/crypto.hpp"

#include <algorithm>
#include <charconv>
#include <chrono>
#include <cstdlib>
#include <ctime>
#include <fstream>
#include <iomanip>
#include <iostream>
#include <locale>
#include <new>
#include <sstream>
#include <string_view>
#include <thread>
#include <utility>
#ifdef __linux__
#include <sys/utsname.h>
#endif

namespace allocation_measurement {
struct Counts {
    std::uint64_t calls = 0;
    std::uint64_t requested_bytes = 0;
};
thread_local bool enabled = false;
thread_local Counts counts;

/** Count successful C++ allocation requests on this thread, not live memory. */
void* allocate(std::size_t size, std::size_t alignment) {
    for (;;) {
        void* result = nullptr;
        const auto actual = size == 0 ? 1 : size;
        if (alignment <= alignof(std::max_align_t)) result = std::malloc(actual);
        else if (::posix_memalign(&result, alignment, actual) != 0) result = nullptr;
        if (result) {
            if (enabled) {
                ++counts.calls;
                counts.requested_bytes += size;
            }
            return result;
        }
        const auto handler = std::get_new_handler();
        if (!handler) throw std::bad_alloc();
        handler();
    }
}

class Scope {
public:
    Scope() {
        if (enabled) throw cupid::Error("nested allocation measurement");
        counts = {};
        enabled = true;
    }
    ~Scope() { enabled = false; }
    Scope(const Scope&) = delete;
    Scope& operator=(const Scope&) = delete;
    Counts finish() { enabled = false; return counts; }
};
} // namespace allocation_measurement

// Replacements belong only to this executable. OpenSSL's C allocations bypass
// them. Counters stay disabled during timing, setup, checks and result cleanup.
void* operator new(std::size_t n) { return allocation_measurement::allocate(n, alignof(std::max_align_t)); }
void* operator new[](std::size_t n) { return ::operator new(n); }
void* operator new(std::size_t n, std::align_val_t a) {
    return allocation_measurement::allocate(n, static_cast<std::size_t>(a));
}
void* operator new[](std::size_t n, std::align_val_t a) { return ::operator new(n, a); }
void* operator new(std::size_t n, const std::nothrow_t&) noexcept {
    try { return ::operator new(n); } catch (...) { return nullptr; }
}
void* operator new[](std::size_t n, const std::nothrow_t&) noexcept {
    try { return ::operator new[](n); } catch (...) { return nullptr; }
}
void* operator new(std::size_t n, std::align_val_t a, const std::nothrow_t&) noexcept {
    try { return ::operator new(n, a); } catch (...) { return nullptr; }
}
void* operator new[](std::size_t n, std::align_val_t a, const std::nothrow_t&) noexcept {
    try { return ::operator new[](n, a); } catch (...) { return nullptr; }
}
void operator delete(void* p) noexcept { std::free(p); }
void operator delete[](void* p) noexcept { std::free(p); }
void operator delete(void* p, std::size_t) noexcept { std::free(p); }
void operator delete[](void* p, std::size_t) noexcept { std::free(p); }
void operator delete(void* p, std::align_val_t) noexcept { std::free(p); }
void operator delete[](void* p, std::align_val_t) noexcept { std::free(p); }
void operator delete(void* p, std::size_t, std::align_val_t) noexcept { std::free(p); }
void operator delete[](void* p, std::size_t, std::align_val_t) noexcept { std::free(p); }
void operator delete(void* p, const std::nothrow_t&) noexcept { std::free(p); }
void operator delete[](void* p, const std::nothrow_t&) noexcept { std::free(p); }
void operator delete(void* p, std::align_val_t, const std::nothrow_t&) noexcept { std::free(p); }
void operator delete[](void* p, std::align_val_t, const std::nothrow_t&) noexcept { std::free(p); }

namespace {
using namespace cupid;
using Clock = std::chrono::steady_clock;
using Counts = allocation_measurement::Counts;
constexpr Amount INPUT_AMOUNT = 100'000;
constexpr Amount FEE = 1'000;
constexpr std::uint64_t PARENT_HEIGHT = 1000;

struct Options {
    std::vector<std::size_t> sizes{1000, 10000, 100000};
    std::size_t samples = 5;
    std::size_t warmup = 2;
    std::string revision = "unspecified";
    std::string source_sha256 = "unspecified";
};
struct Scenario {
    const char* name;
    Block block;
    LedgerDelta expected;
    std::size_t signatures;
};
struct Samples {
    std::vector<double> microseconds;
    std::vector<Counts> allocations;
};
struct Result {
    std::size_t coins;
    std::size_t history;
    const Scenario* scenario;
    Samples sparse;
    Samples materialized;
};

void require(bool condition, const char* reason) {
    if (!condition) throw Error(reason);
}

std::size_t count(std::string_view input, std::size_t minimum, std::size_t maximum) {
    std::size_t value = 0;
    const auto parsed = std::from_chars(input.data(), input.data() + input.size(), value);
    require(!input.empty() && parsed.ec == std::errc{} && parsed.ptr == input.data() + input.size() &&
            value >= minimum && value <= maximum, "invalid benchmark count");
    return value;
}

Options parse_options(int argc, char** argv) {
    Options options;
    for (int i = 1; i < argc; ++i) {
        const std::string_view option(argv[i]);
        require(++i < argc, "missing benchmark option value");
        const std::string_view value(argv[i]);
        if (option == "--samples") options.samples = count(value, 1, 30);
        else if (option == "--warmup") options.warmup = count(value, 1, 10);
        else if (option == "--sizes") {
            options.sizes.clear();
            std::size_t offset = 0;
            do {
                const auto comma = value.find(',', offset);
                const auto part = value.substr(offset, comma == value.npos ? value.npos : comma - offset);
                const auto size = count(part, 16, 500000);
                require(options.sizes.empty() || options.sizes.back() < size, "sizes must strictly increase");
                options.sizes.push_back(size);
                require(options.sizes.size() <= 4, "at most four sizes are supported");
                if (comma == value.npos) break;
                offset = comma + 1;
            } while (true);
        } else if (option == "--source-revision") {
            require(!value.empty() && value.size() <= 128, "invalid source revision label");
            options.revision = value;
        } else if (option == "--source-sha256") {
            require(value.size() == 64 && value.find_first_not_of("0123456789abcdefABCDEF") == value.npos,
                    "source SHA-256 must contain 64 hexadecimal characters");
            options.source_sha256 = value;
        } else throw Error("unknown benchmark option: " + std::string(option));
    }
    return options;
}

void check_allocation_measurement() {
    allocation_measurement::Scope scope;
    auto* scalar = ::operator new(7);
    auto* array = ::operator new[](11);
    auto* aligned = ::operator new(64, std::align_val_t{64});
    const auto measured = scope.finish();
    const auto alignment_ok = reinterpret_cast<std::uintptr_t>(aligned) % 64 == 0;
    ::operator delete(scalar);
    ::operator delete[](array);
    ::operator delete(aligned, std::align_val_t{64});
    require(measured.calls == 3 && measured.requested_bytes == 82 && alignment_ok,
            "C++ allocation counter self-check failed");
}

std::vector<Hash> history_identifiers(std::size_t count) {
    std::vector<Hash> ids;
    ids.reserve(count);
    for (std::size_t i = 0; i < count; ++i) {
        std::array<Byte, 8> encoded{};
        const auto value = static_cast<std::uint64_t>(i);
        for (std::size_t j = 0; j < encoded.size(); ++j) encoded[j] = static_cast<Byte>(value >> (8 * j));
        ids.push_back(tagged_hash("CupidCoin/benchmark/history/v1", encoded));
    }
    return ids;
}

Ledger synthetic_parent(std::size_t coins, std::size_t history, const std::vector<Hash>& ids,
                        const Hash& owner) {
    require(coins <= history && history <= ids.size(), "inconsistent synthetic parent sizes");
    Ledger parent;
    for (std::size_t i = 0; i < history; ++i)
        require(parent.transaction_ids.insert(ids[i]).second, "synthetic history identifier collision");
    for (std::size_t i = 0; i < coins; ++i)
        require(parent.coins.emplace(OutPoint{ids[i], 0},
            Coin{TxOutput{INPUT_AMOUNT, ML_DSA_65, owner}, 1, false}).second,
            "synthetic unspent output collision");
    return parent;
}

/** A fixed synthetic ancestry window; its historical transactions are not replayed. */
std::vector<BlockHeader> synthetic_ancestry(const ConsensusParams& params) {
    std::vector<BlockHeader> ancestry;
    Hash previous = block_id(genesis_block(params).header);
    for (auto height = PARENT_HEIGHT - 10; height <= PARENT_HEIGHT; ++height) {
        BlockHeader header;
        header.network = params.network;
        header.height = height;
        header.previous = previous;
        header.timestamp = params.genesis_timestamp + height * params.target_spacing;
        header.bits = params.pow_limit_bits;
        mine_header(header, params);
        previous = block_id(header);
        ancestry.push_back(header);
    }
    return ancestry;
}

Transaction spend(const OutPoint& previous, const TxOutput& output, const KeyPair& key) {
    Transaction transaction;
    transaction.inputs.push_back({previous, 0xffffffffU, key.public_key(), {}});
    transaction.outputs.push_back({output.amount - FEE, ML_DSA_65, key.owner()});
    transaction.inputs.front().signature = key.sign(signing_message(transaction, 0, {output}));
    return transaction;
}

Scenario scenario(bool signed_spends, const KeyPair& key, const Hash& parent_id,
                  const std::vector<BlockHeader>& ancestry, const ConsensusParams& params) {
    Scenario result{signed_spends ? "two_chained_signed_spends" : "coinbase_only", {}, {}, signed_spends ? 2U : 0U};
    auto& block = result.block;
    block.header.network = params.network;
    block.header.previous = block_id(ancestry.back());
    block.header.height = ancestry.back().height + 1;
    block.header.timestamp = ancestry.back().timestamp + params.target_spacing;
    block.header.bits = required_bits(ancestry, params);
    Transaction coinbase;
    coinbase.network = params.network;
    coinbase.coinbase = true;
    coinbase.coinbase_height = block.header.height;
    coinbase.outputs.push_back({subsidy(block.header.height, params) + result.signatures * FEE,
                               ML_DSA_65, key.owner()});
    block.transactions.push_back(coinbase);
    if (signed_spends) {
        const OutPoint previous{parent_id, 0};
        const Coin coin{TxOutput{INPUT_AMOUNT, ML_DSA_65, key.owner()}, 1, false};
        const auto first = spend(previous, coin.output, key);
        const auto second = spend({transaction_id(first), 0}, first.outputs.front(), key);
        block.transactions.push_back(first);
        block.transactions.push_back(second);
        result.expected.spent.emplace(previous, coin);
        result.expected.created.emplace(OutPoint{transaction_id(second), 0},
            Coin{second.outputs.front(), block.header.height, false});
    }
    result.expected.created.emplace(OutPoint{transaction_id(coinbase), 0},
        Coin{coinbase.outputs.front(), block.header.height, true});
    for (const auto& transaction : block.transactions)
        require(result.expected.transaction_ids.insert(transaction_id(transaction)).second,
                "benchmark transaction identifier collision");
    block.header.merkle = merkle_root(block.transactions);
    mine_header(block.header, params);
    return result;
}

Ledger expected_result(const Ledger& parent, const LedgerDelta& delta) {
    Ledger result = parent;
    for (const auto& [point, coin] : delta.spent) {
        require(result.coins.at(point) == coin && result.coins.erase(point) == 1,
                "expected spent coin differs from parent");
    }
    for (const auto& [point, coin] : delta.created)
        require(result.coins.emplace(point, coin).second, "expected output would overwrite parent");
    for (const auto& id : delta.transaction_ids)
        require(result.transaction_ids.insert(id).second, "expected transaction identifier exists in parent");
    return result;
}

template <class Operation, class Check>
double timed(Operation operation, Check check) {
    const auto begin = Clock::now();
    const auto result = operation();
    const auto end = Clock::now();
    check(result);
    return std::chrono::duration<double, std::micro>(end - begin).count();
}

template <class Operation, class Check>
Counts counted(Operation operation, Check check) {
    allocation_measurement::Scope scope;
    const auto result = operation();
    const auto allocations = scope.finish();
    check(result);
    return allocations;
}

Result measure(const Options& options, const Ledger& parent, const Scenario& fixture,
               const std::vector<BlockHeader>& ancestry, const ConsensusParams& params) {
    const auto expected = expected_result(parent, fixture.expected);
    const auto sparse = [&] { return validate_block_delta(fixture.block, ancestry, parent,
                                                        params, fixture.block.header.timestamp); };
    const auto materialized = [&] { return validate_block(fixture.block, ancestry, parent,
                                                        params, fixture.block.header.timestamp); };
    const auto check_sparse = [&](const LedgerDelta& value) {
        require(value == fixture.expected, "sparse validation differs from expected delta");
    };
    const auto check_full = [&](const Ledger& value) {
        require(value == expected, "materialized validation differs from expected ledger");
    };
    for (std::size_t i = 0; i < options.warmup; ++i) {
        if (i % 2 == 0) { check_sparse(sparse()); check_full(materialized()); }
        else { check_full(materialized()); check_sparse(sparse()); }
    }
    Result result{parent.coins.size(), parent.transaction_ids.size(), &fixture, {}, {}};
    for (auto* samples : {&result.sparse, &result.materialized}) {
        samples->microseconds.reserve(options.samples);
        samples->allocations.reserve(options.samples);
    }
    for (std::size_t i = 0; i < options.samples; ++i) {
        if (i % 2 == 0) {
            result.sparse.microseconds.push_back(timed(sparse, check_sparse));
            result.materialized.microseconds.push_back(timed(materialized, check_full));
        } else {
            result.materialized.microseconds.push_back(timed(materialized, check_full));
            result.sparse.microseconds.push_back(timed(sparse, check_sparse));
        }
        result.sparse.allocations.push_back(counted(sparse, check_sparse));
        result.materialized.allocations.push_back(counted(materialized, check_full));
    }
    return result;
}

std::string json_string(std::string_view text) {
    std::ostringstream output;
    output << '"';
    for (const auto character : text) {
        const auto byte = static_cast<unsigned char>(character);
        if (byte == '"' || byte == '\\') output << '\\' << character;
        else if (byte < 0x20) output << "\\u00" << std::hex << std::setw(2) << std::setfill('0')
                                    << static_cast<unsigned>(byte) << std::dec;
        else output << character;
    }
    output << '"';
    return output.str();
}

std::string cpu_model() {
#ifdef __linux__
    std::ifstream input("/proc/cpuinfo");
    std::string line;
    while (std::getline(input, line)) {
        if (!line.starts_with("model name")) continue;
        const auto colon = line.find(':');
        if (colon == line.npos) continue;
        const auto first = line.find_first_not_of(" \t", colon + 1);
        if (first != line.npos) return line.substr(first);
    }
#endif
    return "not captured";
}

std::string operating_system() {
#ifdef __linux__
    struct utsname value{};
    if (::uname(&value) == 0) return std::string(value.sysname) + " " + value.release + " " + value.machine;
#endif
    return "not captured";
}

std::string utc_time() {
    const auto time = std::chrono::system_clock::to_time_t(std::chrono::system_clock::now());
    const auto* utc = std::gmtime(&time);
    require(utc != nullptr, "cannot determine benchmark timestamp");
    std::ostringstream output;
    output << std::put_time(utc, "%Y-%m-%dT%H:%M:%SZ");
    return output.str();
}

void print_samples(const Samples& samples) {
    auto sorted = samples.microseconds;
    std::sort(sorted.begin(), sorted.end());
    const auto n = sorted.size();
    const auto median = n % 2 == 0 ? (sorted[n / 2 - 1] + sorted[n / 2]) / 2 : sorted[n / 2];
    std::cout << "{\"median_us\":" << median << ",\"minimum_us\":" << sorted.front()
              << ",\"maximum_us\":" << sorted.back() << ",\"samples_us\":[";
    for (std::size_t i = 0; i < n; ++i) {
        if (i != 0) std::cout << ',';
        std::cout << samples.microseconds[i];
    }
    std::cout << "],\"allocation_samples\":[";
    for (std::size_t i = 0; i < samples.allocations.size(); ++i) {
        if (i != 0) std::cout << ',';
        const auto& allocation = samples.allocations[i];
        std::cout << "{\"calls\":" << allocation.calls << ",\"requested_bytes\":" << allocation.requested_bytes << '}';
    }
    std::cout << "]}";
}

void print_results(const Options& options, const std::string& started, const std::vector<Result>& results) {
    std::cout.imbue(std::locale::classic());
    std::cout << std::fixed << std::setprecision(3)
              << "{\n  \"schema\":1,\n  \"started_utc\":" << json_string(started)
              << ",\n  \"source_revision\":" << json_string(options.revision)
              << ",\n  \"benchmark_source_sha256\":" << json_string(options.source_sha256)
              << ",\n  \"compiler\":" << json_string(__VERSION__)
              << ",\n  \"build_type\":" << json_string(CUPID_BENCH_BUILD_TYPE)
              << ",\n  \"sanitizers\":" << (CUPID_BENCH_SANITIZERS ? "true" : "false")
              << ",\n  \"openssl\":" << json_string(crypto_version())
              << ",\n  \"cpu_model\":" << json_string(cpu_model())
              << ",\n  \"operating_system\":" << json_string(operating_system())
              << ",\n  \"visible_hardware_threads\":" << std::thread::hardware_concurrency()
              << ",\n  \"samples_per_variant\":" << options.samples
              << ",\n  \"warmup_pairs_per_case\":" << options.warmup
              << ",\n  \"parent_height\":" << PARENT_HEIGHT
              << ",\n  \"ancestry_headers\":11"
              << ",\n  \"comparison\":\"current sparse and materialized APIs sharing the validator; not a historical before/after implementation comparison\""
              << ",\n  \"timing_scope\":\"validation call including result allocation; setup, signing, mining, correctness checks and returned-result destruction excluded\""
              << ",\n  \"timed_order\":\"sparse first on even samples, materialized first on odd samples\""
              << ",\n  \"allocation_scope\":\"separate untimed calls; successful calling-thread C++ new requests; excludes C allocation APIs, OpenSSL C allocations, frees, allocator overhead, live bytes and RSS\""
              << ",\n  \"allocation_instrumentation\":\"benchmark-local global new/delete replacements use malloc, posix_memalign and free; counters disabled during timed calls\""
              << ",\n  \"state_scope\":\"synthetic UTXOs and history identifiers with a fixed synthetic ancestry window; historical transactions are not replayed\""
              << ",\n  \"correctness_reference\":\"one expected materialized ledger retained outside timers; every returned delta and ledger compared exactly after validation\""
              << ",\n  \"measurement_limits\":\"same blocks and parent state for both paths; fresh ML-DSA key and signatures per process; repeated in-process calls with warmup; CPU frequency, scheduling and caches uncontrolled; no node throughput, total-memory or database measurement\""
              << ",\n  \"cases\":[\n";
    for (std::size_t i = 0; i < results.size(); ++i) {
        if (i != 0) std::cout << ",\n";
        const auto& result = results[i];
        const auto& fixture = *result.scenario;
        std::cout << "    {\"workload\":" << json_string(fixture.name)
                  << ",\"parent_coins\":" << result.coins << ",\"parent_transaction_ids\":" << result.history
                  << ",\"block_id\":" << json_string(hex(block_id(fixture.block.header)))
                  << ",\"block_bytes\":" << encode_block(fixture.block).size()
                  << ",\"signature_checks\":" << fixture.signatures
                  << ",\"delta_spent\":" << fixture.expected.spent.size()
                  << ",\"delta_created\":" << fixture.expected.created.size()
                  << ",\"delta_transaction_ids\":" << fixture.expected.transaction_ids.size()
                  << ",\"sparse\":";
        print_samples(result.sparse);
        std::cout << ",\"materialized\":";
        print_samples(result.materialized);
        std::cout << '}';
    }
    std::cout << "\n  ]\n}\n";
    require(static_cast<bool>(std::cout), "cannot write benchmark output");
}
} // namespace

int main(int argc, char** argv) {
    try {
        if (argc == 2 && std::string_view(argv[1]) == "--help") {
            std::cout << "Usage: block_validation_bench [--sizes N,N,...] [--samples N] [--warmup N]\n"
                         "                              [--source-revision REV] [--source-sha256 HASH]\n"
                         "Defaults: sizes 1000,10000,100000; 5 timed samples and 2 warmup pairs.\n"
                         "For each coin count, history count ranges from that size to the largest.\n"
                         "Limits: 1..4 increasing sizes in 16..500000; 1..30 samples; 1..10 warmups.\n"
                         "Print JSON samples for sparse and materialized validation of the same blocks.\n"
                         "Allocation counts are separate untimed C++ new requests, not total memory.\n";
            return 0;
        }
        const auto options = parse_options(argc, argv);
        const auto started = utc_time();
        check_allocation_measurement();
        require_crypto();
        const ConsensusParams params;
        const auto key = KeyPair::generate();
        const auto ids = history_identifiers(options.sizes.back());
        const auto ancestry = synthetic_ancestry(params);
        const std::array fixtures{scenario(false, key, ids.front(), ancestry, params),
                                  scenario(true, key, ids.front(), ancestry, params)};
        std::vector<Result> results;
        for (std::size_t i = 0; i < options.sizes.size(); ++i) {
            for (std::size_t j = i; j < options.sizes.size(); ++j) {
                const auto parent = synthetic_parent(options.sizes[i], options.sizes[j], ids, key.owner());
                for (const auto& fixture : fixtures) {
                    std::cerr << "Measuring " << fixture.name << " with " << parent.coins.size()
                              << " coins and " << parent.transaction_ids.size() << " history identifiers\n";
                    results.push_back(measure(options, parent, fixture, ancestry, params));
                }
            }
        }
        print_results(options, started, results);
        return 0;
    } catch (const std::exception& error) {
        std::cerr << "block_validation_bench: " << error.what() << '\n';
        return 1;
    }
}
