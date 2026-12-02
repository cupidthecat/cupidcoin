// Copyright (c) 2026 The CupidCoin developers. Distributed under the MIT license.
#include "cupid/endpoint.hpp"
#include "network_endpoint.hpp"

#include <algorithm>
#include <arpa/inet.h>
#include <cerrno>
#include <charconv>
#include <cstring>
#include <netinet/in.h>

namespace cupid {
namespace {
constexpr std::array<Byte, 12> MAPPED_PREFIX{0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0xff, 0xff};

bool dotted_quad(std::string_view text) {
    for (unsigned part = 0; part < 4; ++part) {
        const auto dot = text.find('.');
        const auto value = text.substr(0, dot);
        if (value.empty() || value.size() > 3 || (value.size() > 1 && value.front() == '0')) return false;
        unsigned number = 0;
        const auto parsed = std::from_chars(value.data(), value.data() + value.size(), number);
        if (parsed.ec != std::errc{} || parsed.ptr != value.data() + value.size() || number > 255) return false;
        if (part == 3) return dot == std::string_view::npos;
        if (dot == std::string_view::npos) return false;
        text.remove_prefix(dot + 1);
    }
    return false;
}

std::uint16_t parse_port(std::string_view text) {
    std::uint64_t value = 0;
    const auto parsed = std::from_chars(text.data(), text.data() + text.size(), value);
    if (text.empty() || parsed.ec != std::errc{} || parsed.ptr != text.data() + text.size() ||
        value == 0 || value > 65535)
        throw Error("endpoint port must be an unsigned decimal integer in 1..65535");
    return static_cast<std::uint16_t>(value);
}
} // namespace

PeerEndpoint PeerEndpoint::parse(std::string_view text) {
    if (text.empty() || std::any_of(text.begin(), text.end(), [](char value) {
            const auto ch = static_cast<unsigned char>(value);
            return ch <= 0x20 || ch >= 0x7f;
        }))
        throw Error("endpoint must contain a numeric address and port without whitespace or NUL");
    if (text.find('%') != std::string_view::npos)
        throw Error("scoped IPv6 endpoints are unsupported");

    Family family;
    std::string_view host, port;
    if (text.front() == '[') {
        const auto end = text.find(']');
        if (end == std::string_view::npos || end + 1 >= text.size() || text[end + 1] != ':')
            throw Error("IPv6 endpoint must use [ADDRESS]:PORT");
        family = Family::ipv6;
        host = text.substr(1, end - 1);
        port = text.substr(end + 2);
    } else {
        const auto colon = text.find(':');
        if (colon == std::string_view::npos || text.find(':', colon + 1) != std::string_view::npos)
            throw Error("endpoint must use IPv4:PORT or [IPv6]:PORT");
        family = Family::ipv4;
        host = text.substr(0, colon);
        port = text.substr(colon + 1);
    }
    const auto number = parse_port(port);
    if (host.empty() || host.size() >= INET6_ADDRSTRLEN)
        throw Error("invalid numeric endpoint address");
    if (family == Family::ipv4 && !dotted_quad(host))
        throw Error("IPv4 endpoint requires four decimal octets");
    if (family == Family::ipv6 && host.find('.') != std::string_view::npos &&
        !dotted_quad(host.substr(host.rfind(':') + 1)))
        throw Error("embedded IPv4 address requires four decimal octets");

    // No resolver is called, and the bounded copy cannot hide a suffix after NUL.
    std::array<char, INET6_ADDRSTRLEN> input{};
    std::copy(host.begin(), host.end(), input.begin());
    std::array<Byte, 16> bytes{};
    if (::inet_pton(family == Family::ipv4 ? AF_INET : AF_INET6, input.data(), bytes.data()) != 1)
        throw Error("invalid numeric endpoint address");
    return from_bytes(family, std::span<const Byte>(bytes).first(family == Family::ipv4 ? 4U : 16U), number);
}

PeerEndpoint PeerEndpoint::loopback(std::uint16_t port) {
    constexpr std::array<Byte, 4> address{127, 0, 0, 1};
    return from_bytes(Family::ipv4, address, port);
}

PeerEndpoint PeerEndpoint::from_bytes(Family family, std::span<const Byte> input, std::uint16_t port) {
    if (port == 0) throw Error("endpoint port must be in 1..65535");
    if ((family != Family::ipv4 && family != Family::ipv6) ||
        input.size() != (family == Family::ipv4 ? 4U : 16U))
        throw Error("endpoint family and address length disagree");
    if (family == Family::ipv6 && std::equal(MAPPED_PREFIX.begin(), MAPPED_PREFIX.end(), input.begin())) {
        family = Family::ipv4;
        input = input.subspan(MAPPED_PREFIX.size());
    }
    if (family == Family::ipv4) {
        if ((input[0] & 0xf0U) == 0xe0U ||
            std::all_of(input.begin(), input.end(), [](Byte value) { return value == 0xff; }))
            throw Error("multicast and limited-broadcast endpoints are unsupported");
    } else {
        if (input[0] == 0xff) throw Error("multicast endpoints are unsupported");
        if (input[0] == 0xfe && (input[1] & 0xc0U) == 0x80U)
            throw Error("link-local IPv6 endpoints are unsupported");
    }
    std::array<Byte, 16> bytes{};
    std::copy(input.begin(), input.end(), bytes.begin());
    return PeerEndpoint(family, bytes, port);
}

std::span<const Byte> PeerEndpoint::address_bytes() const noexcept {
    return std::span<const Byte>(bytes_).first(family_ == Family::ipv4 ? 4U : 16U);
}

bool PeerEndpoint::is_loopback() const noexcept {
    if (family_ == Family::ipv4) return bytes_[0] == 127;
    return bytes_.back() == 1 && std::all_of(bytes_.begin(), bytes_.end() - 1, [](Byte value) { return value == 0; });
}

bool PeerEndpoint::is_unspecified() const noexcept {
    return std::all_of(bytes_.begin(), bytes_.end(), [](Byte value) { return value == 0; });
}

void PeerEndpoint::require_peer() const {
    if (is_unspecified()) throw Error("wildcard endpoints are only valid for listening");
}

std::string PeerEndpoint::to_string() const {
    std::array<char, INET6_ADDRSTRLEN> text{};
    if (!::inet_ntop(transport::socket_family(*this), bytes_.data(), text.data(), static_cast<socklen_t>(text.size())))
        throw Error("cannot format numeric endpoint");
    const auto host = family_ == Family::ipv4 ? std::string(text.data()) : "[" + std::string(text.data()) + "]";
    return host + ":" + std::to_string(port_);
}

namespace transport {
int socket_family(const PeerEndpoint& endpoint) noexcept {
    return endpoint.family() == PeerEndpoint::Family::ipv4 ? AF_INET : AF_INET6;
}

NativeEndpoint native_endpoint(const PeerEndpoint& endpoint) {
    NativeEndpoint result;
    const auto bytes = endpoint.address_bytes();
    if (endpoint.family() == PeerEndpoint::Family::ipv4) {
        sockaddr_in address{};
        address.sin_family = AF_INET;
        address.sin_port = htons(endpoint.port());
        std::memcpy(&address.sin_addr, bytes.data(), bytes.size());
        std::memcpy(&result.address, &address, sizeof(address));
        result.size = sizeof(address);
    } else {
        sockaddr_in6 address{};
        address.sin6_family = AF_INET6;
        address.sin6_port = htons(endpoint.port());
        std::memcpy(&address.sin6_addr, bytes.data(), bytes.size());
        std::memcpy(&result.address, &address, sizeof(address));
        result.size = sizeof(address);
    }
    return result;
}

std::optional<PeerEndpoint> accepted_endpoint(const sockaddr_storage& input, socklen_t size) {
    if (size < sizeof(input.ss_family) || size > sizeof(input)) return std::nullopt;
    try {
        if (input.ss_family == AF_INET && size == sizeof(sockaddr_in)) {
            sockaddr_in address{};
            std::memcpy(&address, &input, sizeof(address));
            return PeerEndpoint::from_bytes(PeerEndpoint::Family::ipv4,
                {reinterpret_cast<const Byte*>(&address.sin_addr), sizeof(address.sin_addr)}, ntohs(address.sin_port));
        }
        if (input.ss_family == AF_INET6 && size == sizeof(sockaddr_in6)) {
            sockaddr_in6 address{};
            std::memcpy(&address, &input, sizeof(address));
            if (address.sin6_scope_id != 0) return std::nullopt;
            return PeerEndpoint::from_bytes(PeerEndpoint::Family::ipv6,
                {reinterpret_cast<const Byte*>(&address.sin6_addr), sizeof(address.sin6_addr)}, ntohs(address.sin6_port));
        }
    } catch (const Error&) {
        return std::nullopt;
    }
    return std::nullopt;
}

[[noreturn]] void endpoint_error(const char* operation, const PeerEndpoint& endpoint, int error) {
    throw Error(std::string(operation) + " " + endpoint.to_string() + ": " + std::strerror(error));
}
} // namespace transport
} // namespace cupid
