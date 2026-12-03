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
}
extern "C" int __real_rename(const char*, const char*);
extern "C" int __wrap_rename(const char* from, const char* to) {
    if (fail_rename) { errno = EIO; return -1; }
    return __real_rename(from, to);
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
} // namespace

int main() {
    try {
        Temp temp;
        exercise(temp.path);
        std::cout << "peer_cache: " << checks << " checks passed\n";
    } catch (const std::exception& error) {
        std::cerr << error.what() << '\n';
        return 1;
    }
}
