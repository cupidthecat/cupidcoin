// Copyright (c) 2026 The CupidCoin developers. Distributed under the MIT license.
#include "dns_bootstrap.hpp"
#include "network_endpoint.hpp"
#include "peer_discovery.hpp"
#include <algorithm>
#include <array>
#include <charconv>
#include <cstring>
#include <memory>
#include <netdb.h>

namespace cupid::transport {
namespace {
bool ascii_letter(char ch) noexcept {
    return (ch >= 'a' && ch <= 'z') || (ch >= 'A' && ch <= 'Z');
}

bool ascii_digit(char ch) noexcept { return ch >= '0' && ch <= '9'; }

struct Seed {
    std::string host;
    std::uint16_t port;
};

Seed parse_seed(std::string_view input) {
    const auto colon = input.find(':');
    if (input.size() > 260 || colon == std::string_view::npos ||
        colon == 0 || colon + 1 == input.size())
        throw Error("DNS seed requires a fully qualified hostname and port");
    auto host = input.substr(0, colon);
    if (host.ends_with('.')) host.remove_suffix(1);
    if (host.size() > 253 || host.find('.') == std::string_view::npos)
        throw Error("DNS seed requires a fully qualified hostname");
    auto labels = host;
    for (;;) {
        const auto dot = labels.find('.');
        const auto label = labels.substr(0, dot);
        if (label.empty() || label.size() > 63 || label.front() == '-' || label.back() == '-' ||
            !std::ranges::all_of(label, [](char ch) {
                return ascii_letter(ch) || ascii_digit(ch) || ch == '-';
            })) throw Error("invalid DNS seed hostname");
        if (dot == std::string_view::npos) {
            if (!std::ranges::any_of(label, ascii_letter))
                throw Error("DNS seed must be a hostname, not a numeric address");
            break;
        }
        labels.remove_prefix(dot + 1);
    }
    const auto service = input.substr(colon + 1);
    std::uint16_t port = 0;
    const auto parsed = std::from_chars(service.data(), service.data() + service.size(), port);
    if (service.size() > 5 || parsed.ec != std::errc{} ||
        parsed.ptr != service.data() + service.size() || port < 1024)
        throw Error("DNS seed port must be in 1024..65535");
    // An absolute DNS name avoids resolver search suffixes.
    return {std::string(host) + '.', port};
}
} // namespace

std::vector<PeerEndpoint> resolve_dns_seed(std::uint32_t network, std::string_view seed) {
    if (network != TESTNET_V1_NETWORK)
        throw Error("DNS bootstrap is available only on testnet-v1");
    const auto parsed = parse_seed(seed);
    const auto service = std::to_string(parsed.port);
    addrinfo hints{};
    hints.ai_family = AF_UNSPEC;
    hints.ai_socktype = SOCK_STREAM;
    hints.ai_protocol = IPPROTO_TCP;
    hints.ai_flags = AI_NUMERICSERV;
    addrinfo* raw = nullptr;
    const auto result = ::getaddrinfo(parsed.host.c_str(), service.c_str(), &hints, &raw);
    if (result != 0) throw Error(std::string("DNS seed lookup failed: ") + ::gai_strerror(result));
    const std::unique_ptr<addrinfo, decltype(&::freeaddrinfo)> records(raw, ::freeaddrinfo);
    // Keep enough prefixes from each family to fill the entire output if the
    // other family has few or no usable answers. An early flood of one family
    // cannot consume the output before we examine the remaining bounded list.
    std::array<std::vector<PeerEndpoint>, 2> candidates;
    for (auto& family : candidates) family.reserve(MAX_DNS_SEED_RESULTS);
    std::size_t first_family = 0;
    std::size_t scanned = 0;
    for (auto* entry = records.get(); entry && scanned < MAX_DNS_SEED_RECORDS &&
         (candidates[0].size() < MAX_DNS_SEED_RESULTS || candidates[1].size() < MAX_DNS_SEED_RESULTS);
         entry = entry->ai_next, ++scanned) {
        if ((entry->ai_family != AF_INET && entry->ai_family != AF_INET6) ||
            !entry->ai_addr || entry->ai_addrlen > sizeof(sockaddr_storage) ||
            entry->ai_addrlen < sizeof(sa_family_t) || entry->ai_socktype != SOCK_STREAM ||
            entry->ai_protocol != IPPROTO_TCP) continue;
        sockaddr_storage native{};
        std::memcpy(&native, entry->ai_addr, entry->ai_addrlen);
        if (native.ss_family != entry->ai_family) continue;
        const auto endpoint = accepted_endpoint(native, entry->ai_addrlen);
        if (!endpoint || !discoverable(*endpoint, parsed.port)) continue;
        const std::size_t family = endpoint->family() == PeerEndpoint::Family::ipv4 ? 0 : 1;
        auto& selected = candidates[family];
        const auto group = address_group(*endpoint);
        if (selected.size() == MAX_DNS_SEED_RESULTS || std::ranges::any_of(selected, [&](const auto& other) {
                return address_group(other) == group;
            })) continue;
        if (candidates[0].empty() && candidates[1].empty()) first_family = family;
        selected.push_back(*endpoint);
    }
    std::vector<PeerEndpoint> endpoints;
    endpoints.reserve(MAX_DNS_SEED_RESULTS);
    // Preserve resolver order within each family and its first eligible family.
    // Alternate while both have candidates; use any remaining capacity for the other.
    for (std::size_t i = 0; i < MAX_DNS_SEED_RESULTS && endpoints.size() < MAX_DNS_SEED_RESULTS; ++i)
        for (const auto family : {first_family, 1 - first_family})
            if (i < candidates[family].size() && endpoints.size() < MAX_DNS_SEED_RESULTS)
                endpoints.push_back(candidates[family][i]);
    if (endpoints.empty()) throw Error("DNS seed returned no eligible public peers");
    return endpoints;
}
} // namespace cupid::transport
