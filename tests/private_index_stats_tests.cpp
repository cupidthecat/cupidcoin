// Copyright (c) 2026 The CupidCoin developers. Distributed under the MIT license.
#include "../src/chain_metadata_index.hpp"
#include "../src/owner_coin_index.hpp"
#include "../src/root_authority.hpp"
#include <sqlite3.h>
#include <array>
#include <iostream>
#include <limits>
#include <string_view>
#include <type_traits>

namespace {
using namespace cupid;
std::size_t checks = 0;
void require(bool condition, std::string_view label) {
    if (!condition) throw Error("test failed: " + std::string(label));
    ++checks;
}
template<class Action> void rejects(Action action, std::string_view reason) {
    try { action(); }
    catch (const CoinViewError& error) {
        require(std::string_view(error.what()).find(reason) != std::string_view::npos,
                "statistics failure retains its storage error and reason");
        return;
    }
    throw Error("accepted invalid private-index statistics");
}

static_assert(std::is_same_v<decltype(detail::RootAuthorityStats{}.cache_bytes), std::uint64_t>);
static_assert(std::is_same_v<decltype(detail::RootAuthorityStats{}.cache_writes), std::uint64_t>);
static_assert(std::is_same_v<decltype(detail::OwnerIndexStats{}.cache_bytes), std::uint64_t>);
static_assert(std::is_same_v<decltype(detail::OwnerIndexStats{}.cache_writes), std::uint64_t>);
static_assert(std::is_same_v<decltype(detail::MetadataIndexStats{}.cache_bytes), std::uint64_t>);
static_assert(std::is_same_v<decltype(detail::MetadataIndexStats{}.cache_writes), std::uint64_t>);

// Replace only statistics reads. The indexes, transactions and page accounting
// still use SQLite, so a rejected observation must leave the workspace usable.
struct Observation {
    sqlite3_int64 cache = 0, writes = 0;
    int failed_operation = -1, failure = SQLITE_OK;
    std::size_t cache_calls = 0, write_calls = 0, legacy_calls = 0;
    bool invalid_arguments = false;
    inline static thread_local Observation* active = nullptr;

    Observation(sqlite3_int64 cache_value, sqlite3_int64 write_value)
        : cache(cache_value), writes(write_value) {
        require(!active, "one statistics observation is active");
        active = this;
    }
    ~Observation() { active = nullptr; }
    Observation(const Observation&) = delete;
    Observation& operator=(const Observation&) = delete;

    void checked(std::size_t expected_cache, std::size_t expected_write) const {
        require(cache_calls == expected_cache && write_calls == expected_write &&
                legacy_calls == 0 && !invalid_arguments,
                "statistics use the 64-bit API without resetting either counter");
    }
};
} // namespace

extern "C" int __real_sqlite3_db_status64(sqlite3*, int, sqlite3_int64*, sqlite3_int64*, int);
extern "C" int __wrap_sqlite3_db_status64(sqlite3* database, int operation,
                                         sqlite3_int64* current, sqlite3_int64* highwater, int reset) {
    auto* observation = Observation::active;
    if (!observation) return __real_sqlite3_db_status64(database, operation, current, highwater, reset);
    if (!database || !current || !highwater || reset != 0 ||
        (operation != SQLITE_DBSTATUS_CACHE_USED && operation != SQLITE_DBSTATUS_CACHE_WRITE)) {
        observation->invalid_arguments = true;
        return SQLITE_MISUSE;
    }
    if (operation == SQLITE_DBSTATUS_CACHE_USED) {
        ++observation->cache_calls;
        *current = observation->cache;
    } else {
        ++observation->write_calls;
        *current = observation->writes;
    }
    *highwater = 0;
    return operation == observation->failed_operation ? observation->failure : SQLITE_OK;
}
extern "C" int __real_sqlite3_db_status(sqlite3*, int, int*, int*, int);
extern "C" int __wrap_sqlite3_db_status(sqlite3* database, int operation,
                                       int* current, int* highwater, int reset) {
    if (Observation::active) ++Observation::active->legacy_calls;
    return __real_sqlite3_db_status(database, operation, current, highwater, reset);
}

namespace {
template<class Read> void counter_values(const Read& read) {
    const auto original = read();
    constexpr auto above_int = static_cast<sqlite3_int64>(std::numeric_limits<int>::max()) + 1;
    constexpr auto largest = std::numeric_limits<sqlite3_int64>::max();
    constexpr std::array<std::array<sqlite3_int64, 2>, 4> values{{
        {0, 0}, {above_int, above_int + 1},
        {sqlite3_int64{1} << 40, (sqlite3_int64{1} << 48) + 13}, {largest, largest - 1}
    }};
    for (const auto& value : values) {
        Observation observation(value[0], value[1]);
        const auto first = read();
        require(first.cache_bytes == static_cast<std::uint64_t>(value[0]) &&
                first.cache_writes == static_cast<std::uint64_t>(value[1]),
                "both counters preserve every bit of a nonnegative SQLite result");
        observation.checked(1, 1);
        const auto second = read();
        require(second.cache_bytes == first.cache_bytes && second.cache_writes == first.cache_writes,
                "a repeated read preserves cumulative counter values");
        observation.checked(2, 2);
    }
    for (const auto operation : {SQLITE_DBSTATUS_CACHE_USED, SQLITE_DBSTATUS_CACHE_WRITE}) {
        for (const auto failure : {SQLITE_ERROR, SQLITE_MISUSE}) {
            Observation observation(above_int, largest);
            observation.failed_operation = operation;
            observation.failure = failure;
            rejects([&] { (void)read(); }, "cannot measure");
            observation.checked(1, operation == SQLITE_DBSTATUS_CACHE_USED ? 0 : 1);
        }
        {
            Observation observation(operation == SQLITE_DBSTATUS_CACHE_USED ? -1 : above_int,
                                    operation == SQLITE_DBSTATUS_CACHE_WRITE ? -1 : largest);
            rejects([&] { (void)read(); }, "cannot measure");
            observation.checked(1, 1);
        }
        const auto recovered = read();
        require(recovered.file_bytes == original.file_bytes && recovered.cache_writes == original.cache_writes,
                "failed observations preserve the real database and its cumulative writes");
    }
}
Hash value(Byte first) {
    Hash result{};
    result.front() = first;
    return result;
}

void root_authority() {
    detail::RootAuthority authority;
    authority.begin();
    {
        Observation observation(1, 1);
        rejects([&] { (void)authority.stats(); }, "idle connection");
        observation.checked(0, 0);
    }
    const auto id = value(1), root = value(2);
    authority.insert(id, root);
    authority.commit();
    counter_values([&] { return authority.stats(); });
    require(authority.size() == 1 && authority.require(id) == root,
            "statistics failures leave root authentication and its record count intact");
}

void metadata_index() {
    detail::ChainMetadataIndex index;
    {
        auto preparation = index.prepare(true);
        index.begin();
        {
            Observation observation(1, 1);
            rejects([&] { (void)index.stats(); }, "idle index");
            observation.checked(0, 0);
        }
        index.commit();
    }
    counter_values([&] { return index.stats(); });
    index.require_usable();
    require(index.stats().nodes == 0, "statistics failures do not add metadata or invalidate its workspace");
}

void owner_index() {
    detail::OwnerCoinIndex index;
    const auto tip = value(3), primary = value(4), recipient = value(5);
    const OutPoint point{value(6), 0};
    const Coin coin{{COIN, ML_DSA_65, recipient}, 1, false};
    index.build(tip, primary, [&](const auto& consume) {
        {
            Observation observation(1, 1);
            rejects([&] { (void)index.stats(); }, "idle connection");
            observation.checked(0, 0);
        }
        consume(point, coin);
        return std::size_t{1};
    });
    counter_values([&] { return index.stats(); });
    std::size_t found = 0;
    const auto complete = index.visit(tip, primary, 1, recipient, [&](const auto& actual_point, const auto& actual_coin) {
        require(actual_point == point && actual_coin == coin,
                "statistics failures preserve the authenticated owner coin");
        ++found;
        return true;
    });
    require(complete && found == 1 && index.stats().coins == 1,
            "owner publication remains complete after rejected observations");
}
} // namespace

int main() {
    try {
        root_authority();
        metadata_index();
        owner_index();
        std::cout << "private index statistics: " << checks << " checks passed\n";
        return 0;
    } catch (const std::exception& error) {
        std::cerr << error.what() << '\n';
        return 1;
    }
}
