// Copyright (c) 2026 The CupidCoin developers. Distributed under the MIT license.
#include "peer_cache.hpp"
#include "cupid/crypto.hpp"
#include "cupid/storage.hpp"
#include <algorithm>
#include <cerrno>
#include <cstring>
#include <fcntl.h>
#include <optional>
#include <sys/stat.h>
#include <unistd.h>

namespace cupid {
namespace {
constexpr std::array<Byte, 8> MAGIC{'C', 'U', 'P', 'P', 'E', 'E', 'R', 1};
constexpr std::size_t MAX_PEERS = 64;
constexpr std::size_t PREFIX = MAGIC.size() + 4 + Hash{}.size() + 1;
constexpr std::size_t RECORD = 19;
constexpr std::size_t MAX_FILE = PREFIX + MAX_PEERS * RECORD + Hash{}.size();
constexpr std::string_view TAG = "CupidCoin/peer-cache/v1";

bool contains(const std::vector<PeerEndpoint>& peers, const PeerEndpoint& endpoint) {
    return std::find(peers.begin(), peers.end(), endpoint) != peers.end();
}

Bytes encode(std::uint32_t network, const Hash& genesis, const std::vector<PeerEndpoint>& peers) {
    Bytes data(MAGIC.begin(), MAGIC.end());
    data.reserve(MAX_FILE);
    for (unsigned i = 0; i < 4; ++i) data.push_back(static_cast<Byte>(network >> (8 * i)));
    data.insert(data.end(), genesis.begin(), genesis.end());
    data.push_back(static_cast<Byte>(peers.size()));
    for (const auto& endpoint : peers) {
        const bool ipv4 = endpoint.family() == PeerEndpoint::Family::ipv4;
        data.push_back(ipv4 ? 4 : 6);
        const auto address = endpoint.address_bytes();
        data.insert(data.end(), address.begin(), address.end());
        if (ipv4) data.insert(data.end(), 12, 0);
        data.push_back(static_cast<Byte>(endpoint.port()));
        data.push_back(static_cast<Byte>(endpoint.port() >> 8));
    }
    const auto checksum = tagged_hash(TAG, data);
    data.insert(data.end(), checksum.begin(), checksum.end());
    return data;
}

std::vector<PeerEndpoint> decode(std::span<const Byte> data, std::uint32_t network, const Hash& genesis) {
    if (data.size() < PREFIX + Hash{}.size() || data.size() > MAX_FILE ||
        !std::equal(MAGIC.begin(), MAGIC.end(), data.begin()))
        throw Error("invalid peer cache format");
    const auto count = data[PREFIX - 1];
    if (count > MAX_PEERS || data.size() != PREFIX + count * RECORD + Hash{}.size())
        throw Error("invalid peer cache length");
    const auto payload = data.first(data.size() - Hash{}.size());
    const auto checksum = tagged_hash(TAG, payload);
    if (!std::equal(checksum.begin(), checksum.end(), data.last(checksum.size()).begin()))
        throw Error("peer cache checksum mismatch");
    std::uint32_t stored_network = 0;
    for (unsigned i = 0; i < 4; ++i)
        stored_network |= static_cast<std::uint32_t>(data[MAGIC.size() + i]) << (8 * i);
    if (stored_network != network ||
        !std::equal(genesis.begin(), genesis.end(), data.subspan(MAGIC.size() + 4, genesis.size()).begin()))
        throw Error("peer cache belongs to another network or genesis");
    std::vector<PeerEndpoint> peers;
    peers.reserve(count);
    for (std::size_t i = 0; i < count; ++i) {
        const auto record = data.subspan(PREFIX + i * RECORD, RECORD);
        const bool ipv4 = record[0] == 4;
        if ((!ipv4 && record[0] != 6) ||
            (ipv4 && std::any_of(record.begin() + 5, record.begin() + 17, [](Byte byte) { return byte != 0; })))
            throw Error("invalid peer cache address encoding");
        const auto port = static_cast<std::uint16_t>(record[17] | (static_cast<unsigned>(record[18]) << 8));
        const auto family = ipv4 ? PeerEndpoint::Family::ipv4 : PeerEndpoint::Family::ipv6;
        auto endpoint = PeerEndpoint::from_bytes(family, record.subspan(1, ipv4 ? 4U : 16U), port);
        endpoint.require_peer();
        if (endpoint.family() != family || contains(peers, endpoint))
            throw Error("noncanonical or duplicate peer cache address");
        peers.push_back(endpoint);
    }
    return peers;
}

// Open nonblocking so a misplaced FIFO cannot stall startup. Read no more
// than one byte beyond the format limit, even if the file grows after stat.
std::optional<Bytes> read_cache(const std::filesystem::path& path) {
    const int fd = ::open(path.c_str(), O_RDONLY | O_CLOEXEC | O_NOFOLLOW | O_NONBLOCK);
    if (fd < 0) {
        if (errno == ENOENT) return std::nullopt;
        throw Error(std::string("open peer cache: ") + std::strerror(errno));
    }
    struct Close { int fd; ~Close() { ::close(fd); } } close{fd};
    struct stat info{};
    if (::fstat(fd, &info) != 0 || !S_ISREG(info.st_mode) || info.st_size < 0 ||
        static_cast<std::uint64_t>(info.st_size) > MAX_FILE)
        throw Error("peer cache is not a regular file or exceeds its size limit");
    std::array<Byte, MAX_FILE + 1> buffer{};
    std::size_t size = 0;
    while (size < buffer.size()) {
        const auto count = ::read(fd, buffer.data() + size, buffer.size() - size);
        if (count < 0 && errno == EINTR) continue;
        if (count < 0) throw Error(std::string("read peer cache: ") + std::strerror(errno));
        if (count == 0) break;
        size += static_cast<std::size_t>(count);
    }
    if (size > MAX_FILE || size != static_cast<std::uint64_t>(info.st_size))
        throw Error("peer cache size changed while reading or exceeds its limit");
    return Bytes(buffer.begin(), buffer.begin() + static_cast<std::ptrdiff_t>(size));
}
} // namespace

PeerCache::PeerCache(std::filesystem::path path, std::uint32_t network, const Hash& genesis)
    : path_(std::move(path)), network_(network), genesis_(genesis) {
    if (const auto data = read_cache(path_)) peers_ = decode(*data, network_, genesis_);
}

void PeerCache::append_to(std::vector<PeerEndpoint>& peers) const {
    for (const auto& endpoint : peers_) {
        if (peers.size() >= MAX_PEERS) break;
        if (!contains(peers, endpoint)) peers.push_back(endpoint);
    }
}

void PeerCache::remember(const PeerEndpoint& endpoint) {
    endpoint.require_peer();
    if (contains(peers_, endpoint)) return;
    auto next = peers_;
    if (next.size() == MAX_PEERS) next.erase(next.begin());
    next.push_back(endpoint);
    write_file_atomic(path_, encode(network_, genesis_, next));
    peers_.swap(next);
}
} // namespace cupid
