// Copyright (c) 2026 The CupidCoin developers. Distributed under the MIT license.
#include "dns_bootstrap.hpp"
#include "network_endpoint.hpp"
#include <algorithm>
#include <cstring>
#include <iostream>
#include <netdb.h>

using namespace cupid;
using namespace cupid::transport;

namespace {
std::size_t checks = 0;
std::size_t calls = 0;
std::size_t frees = 0;
std::string requested_host, requested_service;
bool valid_hints = false;
int lookup_status = 0;
struct Record {
    NativeEndpoint address;
    addrinfo info{};
};
std::vector<Record> answers;

void check(bool condition, const char* reason) {
    ++checks;
    if (!condition) throw Error(reason);
}

template <typename Action> void rejects(Action&& action, const char* reason) {
    bool failed = false;
    try { action(); } catch (const Error&) { failed = true; }
    check(failed, reason);
}

void add(std::string_view endpoint) {
    const auto parsed = PeerEndpoint::parse(endpoint);
    answers.push_back({native_endpoint(parsed), {}});
    auto& record = answers.back();
    record.info.ai_family = socket_family(parsed);
    record.info.ai_addrlen = record.address.size;
    record.info.ai_socktype = SOCK_STREAM;
    record.info.ai_protocol = IPPROTO_TCP;
}
} // namespace

extern "C" int __wrap_getaddrinfo(const char* node, const char* service,
                                  const addrinfo* hints, addrinfo** result) {
    ++calls;
    requested_host = node;
    requested_service = service;
    valid_hints = hints && hints->ai_family == AF_UNSPEC &&
        hints->ai_socktype == SOCK_STREAM && hints->ai_protocol == IPPROTO_TCP &&
        hints->ai_flags == AI_NUMERICSERV;
    *result = nullptr;
    if (lookup_status != 0) return lookup_status;
    for (std::size_t i = 0; i < answers.size(); ++i) {
        auto& record = answers[i];
        record.info.ai_addr = reinterpret_cast<sockaddr*>(&record.address.address);
        record.info.ai_next = i + 1 < answers.size() ? &answers[i + 1].info : nullptr;
    }
    if (!answers.empty()) *result = &answers.front().info;
    return 0;
}

extern "C" void __wrap_freeaddrinfo(addrinfo* records) {
    if (!answers.empty() && records == &answers.front().info) ++frees;
}

int main() {
    try {
        constexpr auto network = TESTNET_V1_NETWORK;
        for (auto other : {REGTEST_NETWORK, PRIVATE_TEST_NETWORK, std::uint32_t{0}})
            rejects([&] { (void)resolve_dns_seed(other, "seed.example:12345"); },
                    "unsupported network accepted DNS bootstrap");
        for (const auto* malformed : {"", "seed:12345", "127.0.0.1:12345",
            "[2001:db8::1]:12345", "seed..example:12345", "seed.example..:12345",
            "-seed.example:12345", "seed-.example:12345", "seed_example.com:12345",
            "seed.example:0", "seed.example:1023", "seed.example:65536",
            "seed.example:https", "seed.example:+12345", "seed.example:12345:1",
            "seed.example:12345 ", "https://seed.example:12345"})
            rejects([&] { (void)resolve_dns_seed(network, malformed); }, "invalid DNS seed accepted");
        rejects([&] { (void)resolve_dns_seed(network, std::string(64, 'a') + ".example:12345"); },
                "overlong DNS label accepted");
        rejects([&] { (void)resolve_dns_seed(network, std::string(254, 'a') + ":12345"); },
                "overlong DNS name accepted");
        check(calls == 0, "invalid input reached the resolver");

        // Addresses are synthetic records; the test never resolves a name or dials a peer.
        add("127.0.0.1:12345");
        add("10.0.0.1:12345");
        add("192.0.2.1:12345");
        add("0.0.0.0:12345");
        add("[::1]:12345");
        add("[2001:db8::1]:12345");
        add("11.0.1.1:12346");
        add("11.0.1.2:12345");
        answers.back().info.ai_addrlen = 1;
        add("11.0.1.3:12345");
        answers.back().info.ai_family = AF_INET6;
        add("11.0.1.4:12345");
        answers.back().info.ai_socktype = SOCK_DGRAM;
        add("[2600:1234::1]:12345");
        sockaddr_in6 scoped{};
        std::memcpy(&scoped, &answers.back().address.address, sizeof(scoped));
        scoped.sin6_scope_id = 1;
        std::memcpy(&answers.back().address.address, &scoped, sizeof(scoped));
        add("11.0.1.5:12345");
        add("11.0.1.5:12345");
        add("[2600:1234::2]:12345");
        const auto endpoints = resolve_dns_seed(network, "seed.example:12345");
        check(calls == 1 && frees == 1, "lookup or record ownership failed");
        check(requested_host == "seed.example." && requested_service == "12345" && valid_hints,
              "lookup must use an absolute name and TCP numeric service");
        check(endpoints == std::vector{PeerEndpoint::parse("11.0.1.5:12345"),
                                      PeerEndpoint::parse("[2600:1234::2]:12345")},
              "DNS candidates must be public, distinct, and match the selected port");

        answers.clear();
        for (std::size_t i = 1; i <= MAX_DNS_SEED_RESULTS + 1; ++i)
            add("11.0.2." + std::to_string(i) + ":12345");
        const auto limited = resolve_dns_seed(network, "seed.example.:12345");
        check(limited.size() == MAX_DNS_SEED_RESULTS &&
              limited.back() == PeerEndpoint::parse("11.0.2.16:12345"),
              "DNS candidate output exceeded its bound");
        answers.clear();
        for (std::size_t i = 0; i < MAX_DNS_SEED_RECORDS; ++i)
            add("127.0.0.1:12345");
        add("11.0.1.5:12345");
        rejects([&] { (void)resolve_dns_seed(network, "seed.example:12345"); },
                "DNS scan crossed its record limit");
        check(frees == 3, "rejected answer list was not freed");
        answers.clear();
        rejects([&] { (void)resolve_dns_seed(network, "seed.example:12345"); },
                "empty DNS answer accepted");
        lookup_status = EAI_AGAIN;
        rejects([&] { (void)resolve_dns_seed(network, "seed.example:12345"); },
                "temporary DNS failure accepted");
        check(calls == 5 && frees == 3, "unexpected lookup ownership");
        std::cout << checks << " DNS bootstrap checks passed\n";
        return 0;
    } catch (const std::exception& error) {
        std::cerr << error.what() << '\n';
        return 1;
    }
}
