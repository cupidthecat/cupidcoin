// Copyright (c) 2026 The CupidCoin developers. Distributed under the MIT license.
#include "peer_cache.hpp"
#include "cupid/crypto.hpp"
#include "cupid/storage.hpp"
#include "network_wire.hpp"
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
constexpr auto RECORD = transport::PEER_RECORD_BYTES;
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
        const auto record = transport::encode_peer_record(endpoint);
        data.insert(data.end(), record.begin(), record.end());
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
std::optional<Bytes> read_cache(const std::filesystem::path& path, std::size_t limit,
                                bool require_private = false) {
    const int fd = ::open(path.c_str(), O_RDONLY | O_CLOEXEC | O_NOFOLLOW | O_NONBLOCK);
    if (fd < 0) {
        if (errno == ENOENT) return std::nullopt;
        throw Error(std::string("open peer cache: ") + std::strerror(errno));
    }
    struct Close { int fd; ~Close() { ::close(fd); } } close{fd};
    struct stat info{};
    if (::fstat(fd, &info) != 0 || !S_ISREG(info.st_mode) || info.st_size < 0 ||
        static_cast<std::uint64_t>(info.st_size) > limit)
        throw Error("peer cache is not a regular file or exceeds its size limit");
    if (require_private && (info.st_uid != ::geteuid() || info.st_nlink != 1 || (info.st_mode & 0077) != 0))
        throw Error("learned peer cache must be private, regular and owned by this user");
    Bytes buffer(limit + 1);
    std::size_t size = 0;
    while (size < buffer.size()) {
        const auto count = ::read(fd, buffer.data() + size, buffer.size() - size);
        if (count < 0 && errno == EINTR) continue;
        if (count < 0) throw Error(std::string("read peer cache: ") + std::strerror(errno));
        if (count == 0) break;
        size += static_cast<std::size_t>(count);
    }
    if (size > limit || size != static_cast<std::uint64_t>(info.st_size))
        throw Error("peer cache size changed while reading or exceeds its limit");
    buffer.resize(size);
    return buffer;
}
} // namespace

PeerCache::PeerCache(std::filesystem::path path, std::uint32_t network, const Hash& genesis)
    : path_(std::move(path)), network_(network), genesis_(genesis) {
    if (const auto data = read_cache(path_, MAX_FILE)) peers_ = decode(*data, network_, genesis_);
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

namespace cupid::transport {
namespace {
constexpr std::array<Byte, 8> LEARNED_MAGIC{'C', 'U', 'P', 'L', 'E', 'A', 'R', 1};
constexpr std::size_t LEARNED_PREFIX = LEARNED_MAGIC.size() + 4 + Hash{}.size() + 2 + 1;
constexpr std::size_t LEARNED_RECORD = PEER_RECORD_BYTES + AddressGroup{}.size() + 8;
constexpr std::size_t LEARNED_MAX_FILE = LEARNED_PREFIX + MAX_LEARNED_PEERS * LEARNED_RECORD + Hash{}.size();
constexpr std::string_view LEARNED_TAG = "CupidCoin/learned-peer-cache/v1";
constexpr std::uint64_t WRITE_INTERVAL = 5 * 60;

bool valid_source(const AddressGroup& source) {
    return source[0] == 6 || (source[0] == 4 && source[4] == 0 && source[5] == 0 && source[6] == 0);
}

bool fresh(const LearnedPeerRecord& record, std::uint64_t now) noexcept {
    return record.confirmed_at <= now && now - record.confirmed_at < LEARNED_CACHE_LIFETIME;
}

Bytes encode_learned(std::uint32_t network, const Hash& genesis, std::uint16_t port,
                     std::span<const LearnedPeerRecord> records) {
    Bytes data(LEARNED_MAGIC.begin(), LEARNED_MAGIC.end());
    data.reserve(LEARNED_PREFIX + records.size() * LEARNED_RECORD + Hash{}.size());
    wire::put32(data, network);
    wire::put_hash(data, genesis);
    data.push_back(static_cast<Byte>(port));
    data.push_back(static_cast<Byte>(port >> 8));
    data.push_back(static_cast<Byte>(records.size()));
    for (const auto& entry : records) {
        const auto record = encode_peer_record(entry.endpoint);
        data.insert(data.end(), record.begin(), record.end());
        data.insert(data.end(), entry.reported_by.begin(), entry.reported_by.end());
        for (unsigned shift = 0; shift < 64; shift += 8)
            data.push_back(static_cast<Byte>(entry.confirmed_at >> shift));
    }
    wire::put_hash(data, tagged_hash(LEARNED_TAG, data));
    return data;
}

std::vector<LearnedPeerRecord> decode_learned(std::span<const Byte> data, std::uint32_t network,
                                            const Hash& genesis, std::uint16_t port) {
    if (data.size() < LEARNED_PREFIX + Hash{}.size() ||
        !std::ranges::equal(LEARNED_MAGIC, data.first(LEARNED_MAGIC.size())))
        throw Error("invalid learned peer cache format");
    const auto count = data[LEARNED_PREFIX - 1];
    if (count > MAX_LEARNED_PEERS || data.size() != LEARNED_PREFIX + count * LEARNED_RECORD + Hash{}.size())
        throw Error("invalid learned peer cache length");
    if (tagged_hash(LEARNED_TAG, data.first(data.size() - Hash{}.size())) != wire::get_hash(data.last(Hash{}.size())))
        throw Error("learned peer cache checksum mismatch");
    if (wire::get32(data.subspan(8, 4)) != network || wire::get_hash(data.subspan(12, Hash{}.size())) != genesis ||
        (data[LEARNED_PREFIX - 3] | (data[LEARNED_PREFIX - 2] << 8)) != port)
        throw Error("learned peer cache belongs to another network, genesis or discovery port");

    std::vector<LearnedPeerRecord> peers;
    peers.reserve(count);
    for (std::size_t i = 0; i < count; ++i) {
        const auto record = data.subspan(LEARNED_PREFIX + i * LEARNED_RECORD, LEARNED_RECORD);
        const auto endpoint = decode_discovered_peer(record.first(PEER_RECORD_BYTES), port);
        AddressGroup source{};
        std::ranges::copy(record.subspan(PEER_RECORD_BYTES, source.size()), source.begin());
        std::uint64_t time = 0;
        for (std::size_t byte = 0; byte < 8; ++byte)
            time |= std::uint64_t{record[PEER_RECORD_BYTES + source.size() + byte]} << (8 * byte);
        if (!endpoint || !valid_source(source) || time == 0 || (!peers.empty() && time < peers.back().confirmed_at))
            throw Error("invalid learned peer cache record");
        const auto target = address_group(*endpoint);
        if (source == target || std::ranges::any_of(peers, [&](const LearnedPeerRecord& peer) {
                return address_group(peer.endpoint) == target;
            }) || std::ranges::count(peers, source, &LearnedPeerRecord::reported_by) >=
                      static_cast<std::ptrdiff_t>(MAX_FROM_REPORTER))
            throw Error("learned peer cache exceeds prefix limits");
        peers.push_back({*endpoint, source, time});
    }
    return peers;
}
} // namespace

LearnedPeerCache::LearnedPeerCache(std::filesystem::path path, std::uint32_t network, const Hash& genesis,
                                   std::uint16_t discovery_port, std::uint64_t now)
    : path_(std::move(path)), network_(network), genesis_(genesis), port_(discovery_port) {
    if (port_ < 1024 || now == 0) throw Error("learned peer cache requires a discovery port and usable clock");
    if (const auto data = read_cache(path_, LEARNED_MAX_FILE, true)) {
        records_ = decode_learned(*data, network_, genesis_, port_);
        std::erase_if(records_, [&](const auto& record) { return !fresh(record, now); });
    }
}

void LearnedPeerCache::remember(const PeerEndpoint& endpoint, const AddressGroup& source, std::uint64_t now) {
    const auto target = address_group(endpoint);
    if (now == 0 || !valid_source(source) || source == target || !discoverable(endpoint, port_))
        throw Error("invalid learned peer cache observation");
    const auto previous = std::ranges::find(records_, endpoint, &LearnedPeerRecord::endpoint);
    if (previous != records_.end() && previous->reported_by == source &&
        fresh(*previous, now) && now - previous->confirmed_at < WRITE_INTERVAL) return;

    auto next = records_;
    std::erase_if(next, [&](const auto& record) {
        return !fresh(record, now) || address_group(record.endpoint) == target;
    });
    if (std::ranges::count(next, source, &LearnedPeerRecord::reported_by) >=
        static_cast<std::ptrdiff_t>(MAX_FROM_REPORTER))
        next.erase(std::ranges::find(next, source, &LearnedPeerRecord::reported_by));
    if (next.size() == MAX_LEARNED_PEERS) next.erase(next.begin());
    next.push_back({endpoint, source, now});
    write_file_atomic(path_, encode_learned(network_, genesis_, port_, next));
    records_.swap(next);
}
} // namespace cupid::transport
