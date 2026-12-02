// Copyright (c) 2026 The CupidCoin developers. Distributed under the MIT license.
#pragma once
#include "cupid/endpoint.hpp"
#include <optional>
#include <sys/socket.h>

namespace cupid::transport {
/** Owned, zero-initialized native address; only size bytes are passed to the OS. */
struct NativeEndpoint {
    sockaddr_storage address{};
    socklen_t size{};
};

int socket_family(const PeerEndpoint& endpoint) noexcept;
NativeEndpoint native_endpoint(const PeerEndpoint& endpoint);
/** Reject incomplete/unsupported native records before reading their payload. */
std::optional<PeerEndpoint> accepted_endpoint(const sockaddr_storage& address, socklen_t size);
/** Preserve the reported errno while formatting an endpoint-specific error. */
[[noreturn]] void endpoint_error(const char* operation, const PeerEndpoint& endpoint, int error);
} // namespace cupid::transport
