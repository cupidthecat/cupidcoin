// Copyright (c) 2026 The CupidCoin developers. Distributed under the MIT license.
#include "peer_cache.hpp"
#include "cupid/crypto.hpp"
#include "cupid/storage.hpp"
#include <algorithm>
#include <cerrno>
#include <cstdio>
#include <cstdlib>
#include <iostream>
#include <sys/stat.h>
#include <unistd.h>

using namespace cupid;
namespace {
bool fail_rename = false;
bool fail_directory_sync = false;
}
extern "C" int __real_rename(const char*, const char*);
extern "C" int __wrap_rename(const char* from, const char* to) {
    if (fail_rename) { errno = EIO; return -1; }
    return __real_rename(from, to);
}
extern "C" int __real_fsync(int);
extern "C" int __wrap_fsync(int fd) {
    struct stat info{};
    if (fail_directory_sync && ::fstat(fd, &info) == 0 && S_ISDIR(info.st_mode)) {
        errno = EIO;
        return -1;
    }
    return __real_fsync(fd);
}
namespace {
std::size_t checks = 0;
void check(bool condition, const char* message) {
    if (!condition) throw Error(message);
    ++checks;
}
template<class F> void rejects(F action) {
    try { action(); } catch (const Error&) { ++checks; return; }
    throw Error("accepted an invalid peer cache");
}
struct Temp {
    std::filesystem::path path;
    Temp() {
        char name[] = "/tmp/cupid-peer-cache-XXXXXX";
        if (!::mkdtemp(name)) throw Error("create peer cache fixture");
        path = name;
    }
    ~Temp() { std::error_code error; std::filesystem::remove_all(path, error); }
};
std::vector<PeerEndpoint> loaded(const PeerCache& cache) {
    std::vector<PeerEndpoint> endpoints;
    cache.append_to(endpoints);
    return endpoints;
}
void rechecksum(Bytes& data) {
    const auto checksum = tagged_hash("CupidCoin/peer-cache/v1", std::span<const Byte>(data).first(data.size() - 48));
    std::copy(checksum.begin(), checksum.end(), data.end() - 48);
}
void exercise(const std::filesystem::path& directory) {
    const auto path = directory / "peers.dat";
    Hash genesis{};
    genesis.fill(42);
    const auto ipv4 = PeerEndpoint::parse("127.0.0.1:39201");
    const auto ipv6 = PeerEndpoint::parse("[::1]:39202");
    PeerCache cache(path, REGTEST_NETWORK, genesis);
    check(loaded(cache).empty() && !std::filesystem::exists(path), "missing cache stays absent");
    cache.remember(ipv4);
    cache.remember(ipv6);
    const auto original = read_file(path, 2048);
    check(loaded(PeerCache(path, REGTEST_NETWORK, genesis)) == std::vector{ipv4, ipv6}, "both families survive restart");
    struct stat before{}, after{};
    check(::stat(path.c_str(), &before) == 0 && (before.st_mode & 0777) == 0600, "private publication");
    cache.remember(PeerEndpoint::parse("[::ffff:127.0.0.1]:39201"));
    check(::stat(path.c_str(), &after) == 0 && before.st_ino == after.st_ino && read_file(path, 2048) == original,
          "a normalized duplicate does not republish");
    auto explicit_peers = std::vector{ipv6, PeerEndpoint::loopback(39203)};
    cache.append_to(explicit_peers);
    check(explicit_peers == std::vector{ipv6, PeerEndpoint::loopback(39203), ipv4}, "explicit peers retain precedence");
    rejects([&] { cache.remember(PeerEndpoint::parse("0.0.0.0:1")); });
    rejects([&] { PeerCache wrong(path, REGTEST_NETWORK + 1, genesis); });
    rejects([&] { PeerCache wrong(path, REGTEST_NETWORK, Hash{}); });

    const auto new_peer = PeerEndpoint::loopback(39203);
    fail_rename = true;
    rejects([&] { cache.remember(new_peer); });
    fail_rename = false;
    check(read_file(path, 2048) == original && loaded(cache) == std::vector{ipv4, ipv6},
          "failed rename preserves the previous cache and its in-memory state");
    cache.remember(new_peer);
    check(loaded(PeerCache(path, REGTEST_NETWORK, genesis)) == std::vector{ipv4, ipv6, new_peer},
          "successful retry publishes the new destination");

    // Exercise every truncated prefix and independently checksummed malformed records.
    const auto bad = directory / "bad.dat";
    const auto reject_bytes = [&](const Bytes& data) {
        write_file_atomic(bad, data);
        rejects([&] { PeerCache wrong(bad, REGTEST_NETWORK, genesis); });
        check(read_file(bad, 4096) == data, "rejected cache is preserved");
    };
    for (std::size_t i = 0; i < original.size(); ++i)
        reject_bytes(Bytes(original.begin(), original.begin() + static_cast<std::ptrdiff_t>(i)));
    auto damaged = original;
    damaged.back() ^= 1;
    reject_bytes(damaged);
    for (const auto offset : {std::size_t{61}, std::size_t{66}, std::size_t{60}}) {
        damaged = original;
        damaged[offset] = 255;
        rechecksum(damaged);
        reject_bytes(damaged);
    }
    damaged = original;
    damaged[78] = damaged[79] = 0;
    rechecksum(damaged);
    reject_bytes(damaged);
    damaged = original;
    std::copy_n(damaged.begin() + 61, 19, damaged.begin() + 80);
    rechecksum(damaged);
    reject_bytes(damaged);
    damaged = original;
    damaged.insert(damaged.end(), 1, 0);
    reject_bytes(damaged);
    reject_bytes(Bytes(4096, 0));
    std::filesystem::remove(bad);
    check(::mkfifo(bad.c_str(), 0600) == 0, "create FIFO fixture");
    rejects([&] { PeerCache wrong(bad, REGTEST_NETWORK, genesis); });
    std::filesystem::remove(bad);
    std::filesystem::create_symlink(path, bad);
    rejects([&] { PeerCache wrong(bad, REGTEST_NETWORK, genesis); });

    for (std::uint16_t port = 1; port <= 64; ++port) cache.remember(PeerEndpoint::loopback(port));
    const auto full = loaded(PeerCache(path, REGTEST_NETWORK, genesis));
    check(full.size() == 64 && full.front() == PeerEndpoint::loopback(1) &&
          full.back() == PeerEndpoint::loopback(64), "oldest admissions are evicted at capacity");
    check(read_file(path, 2048).size() == 1325, "maximum encoded file size");
    explicit_peers = {ipv6};
    cache.append_to(explicit_peers);
    check(explicit_peers.size() == 64 && explicit_peers.front() == ipv6 &&
          explicit_peers.back() == PeerEndpoint::loopback(63), "merge respects the runtime cap");
}

void learned_cache(const std::filesystem::path& directory) {
    using namespace cupid::transport;
    const auto file = directory / "learned-peers.dat";
    constexpr std::uint16_t port = 39201;
    constexpr std::uint64_t start = 1000000;
    Hash genesis{};
    genesis.fill(19);
    const auto ipv4 = PeerEndpoint::parse("11.0.17.2:39201");
    const auto ipv6 = PeerEndpoint::parse("[2600:1234:5678::2]:39201");
    const auto reporter = address_group(PeerEndpoint::loopback(port));
    auto open = [&](std::uint64_t now) { return LearnedPeerCache(file, REGTEST_NETWORK, genesis, port, now); };
    auto cache = open(start);
    check(cache.records().empty() && !std::filesystem::exists(file), "missing learned cache stays absent");
    cache.remember(ipv4, reporter, start);
    cache.remember(ipv6, reporter, start + 1);
    const std::array expected{LearnedPeerRecord{ipv4, reporter, start}, LearnedPeerRecord{ipv6, reporter, start + 1}};
    check(std::ranges::equal(open(start + 1).records(), expected), "restart preserves endpoints, source and timestamps");
    auto original = read_file(file, 2048);
    cache.remember(ipv4, reporter, start + 299);
    check(read_file(file, 2048) == original, "recent verification does not rewrite the learned cache");
    cache.remember(ipv4, reporter, start + 300);
    check(open(start + 300).records().back() == LearnedPeerRecord{ipv4, reporter, start + 300},
          "verification refresh occurs at the configured interval");
    check(open(start + 299).records().size() == 1, "clock rollback discards future observations");
    check(open(start + 300 + LEARNED_CACHE_LIFETIME - 1).records().size() == 1,
          "a learned route remains available before its age limit");
    check(open(start + 300 + LEARNED_CACHE_LIFETIME).records().empty(), "expiry boundary rejects the old route");

    const auto bytes = read_file(file, 2048);
    const auto extra = PeerEndpoint::parse("11.0.18.2:39201");
    fail_rename = true;
    rejects([&] { cache.remember(extra, reporter, start + 301); });
    fail_rename = false;
    check(read_file(file, 2048) == bytes && cache.records().size() == 2,
          "failed rename keeps both snapshots at the last acknowledged state");
    fail_directory_sync = true;
    rejects([&] { cache.remember(extra, reporter, start + 301); });
    fail_directory_sync = false;
    check(cache.records().size() == 2 && open(start + 301).records().size() == 3,
          "an uncertain directory sync is reconciled by reopening");
    cache = open(start + 301);
    rejects([&] { cache.remember(PeerEndpoint::loopback(port), reporter, start + 302); });
    rejects([&] { cache.remember(extra, address_group(extra), start + 302); });
    rejects([&] { LearnedPeerCache wrong(file, PRIVATE_TEST_NETWORK, genesis, port, start + 302); });
    rejects([&] { LearnedPeerCache wrong(file, REGTEST_NETWORK, Hash{}, port, start + 302); });
    rejects([&] { LearnedPeerCache wrong(file, REGTEST_NETWORK, genesis, port + 1, start + 302); });

    const auto bad = directory / "bad-learned.dat";
    const auto reject_bytes = [&](const Bytes& data) {
        write_file_atomic(bad, data);
        rejects([&] { LearnedPeerCache wrong(bad, REGTEST_NETWORK, genesis, port, start + 302); });
        check(read_file(bad, 4096) == data, "invalid learned snapshots stay intact");
    };
    original = read_file(file, 2048);
    for (std::size_t i = 0; i < original.size(); ++i)
        reject_bytes(Bytes(original.begin(), original.begin() + static_cast<std::ptrdiff_t>(i)));
    auto damaged = original;
    damaged.back() ^= 1;
    reject_bytes(damaged);
    auto rehash = [](Bytes& data) {
        const auto digest = tagged_hash("CupidCoin/learned-peer-cache/v1",
            std::span<const Byte>(data).first(data.size() - Hash{}.size()));
        std::ranges::copy(digest, data.end() - static_cast<std::ptrdiff_t>(digest.size()));
    };
    for (const auto offset : {std::size_t{62}, std::size_t{63}, std::size_t{82}, std::size_t{86}}) {
        damaged = original;
        damaged[offset] = 255;
        rehash(damaged);
        reject_bytes(damaged);
    }
    damaged = original;
    std::copy_n(damaged.begin() + 63, 19, damaged.begin() + 97);
    rehash(damaged);
    reject_bytes(damaged);
    damaged = original;
    std::fill_n(damaged.begin() + 89, 8, 0);
    rehash(damaged);
    reject_bytes(damaged);
    check(::chmod(file.c_str(), 0644) == 0, "expose fixture to group and others");
    rejects([&] { (void)open(start + 302); });
    check(::chmod(file.c_str(), 0600) == 0, "restore private fixture mode");
    std::filesystem::remove(bad);
    check(::mkfifo(bad.c_str(), 0600) == 0, "create learned FIFO fixture");
    rejects([&] { LearnedPeerCache wrong(bad, REGTEST_NETWORK, genesis, port, start + 302); });
    std::filesystem::remove(bad);
    std::filesystem::create_hard_link(file, bad);
    rejects([&] { (void)open(start + 302); });
    std::filesystem::remove(bad);
    std::filesystem::create_symlink(file, bad);
    rejects([&] { LearnedPeerCache wrong(bad, REGTEST_NETWORK, genesis, port, start + 302); });

    const auto capacity = directory / "full-learned.dat";
    LearnedPeerCache full(capacity, REGTEST_NETWORK, genesis, port, start);
    for (unsigned i = 0; i < 35; ++i) {
        const auto group = address_group(PeerEndpoint::parse("127.0." + std::to_string(i / 5) + ".1:39201"));
        full.remember(PeerEndpoint::parse("11.1." + std::to_string(i) + ".1:39201"), group, start + i);
    }
    check(full.records().size() == 28 && full.records().front().confirmed_at == start + 1,
          "the fifth route evicts the oldest member of a full source group");
    for (unsigned i = 35; i < 40; ++i) {
        const auto group = address_group(PeerEndpoint::parse("127.0." + std::to_string(i) + ".1:39201"));
        full.remember(PeerEndpoint::parse("11.1." + std::to_string(i) + ".1:39201"), group, start + i);
    }
    LearnedPeerCache reopened(capacity, REGTEST_NETWORK, genesis, port, start + 40);
    check(reopened.records().size() == MAX_LEARNED_PEERS && reopened.records().front().confirmed_at == start + 2,
          "the total cap evicts the oldest record and survives restart");
    const auto replacement = PeerEndpoint::parse("11.1.39.2:39201");
    full.remember(replacement, reporter, start + 41);
    check(full.records().size() == MAX_LEARNED_PEERS && full.records().back().endpoint == replacement,
          "a new verified address replaces the older endpoint in its target prefix");
}
} // namespace

int main() {
    try {
        Temp temp;
        exercise(temp.path);
        learned_cache(temp.path);
        std::cout << "peer_cache: " << checks << " checks passed\n";
    } catch (const std::exception& error) {
        std::cerr << error.what() << '\n';
        return 1;
    }
}
