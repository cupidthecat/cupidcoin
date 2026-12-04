// Copyright (c) 2026 The CupidCoin developers. Distributed under the MIT license.
#pragma once
#include "cupid/types.hpp"
#include <memory>

namespace cupid::detail {
inline constexpr int ROOT_AUTHORITY_CACHE_KIB = 1024;

struct RootAuthorityStats {
    std::size_t records = 0;
    std::uint64_t file_bytes = 0;
    std::uint64_t cache_bytes = 0;
    std::uint64_t cache_writes = 0;
};

/** Process-local authority for immutable, already validated branch roots.
 * The private key and record count stay in memory; rows spill to a transient
 * database. Never sign a root read from unverified persistent storage.
 * Writers are synchronous. A failed operation invalidates this authority.
 */
class RootAuthority {
public:
    RootAuthority();
    ~RootAuthority();
    RootAuthority(const RootAuthority&) = delete;
    RootAuthority& operator=(const RootAuthority&) = delete;
    void begin();
    void insert(const Hash& id, const Hash& root);
    void commit();
    Hash require(const Hash& id) const;
    std::size_t size() const;
    RootAuthorityStats stats() const;
private:
    struct Impl;
    std::unique_ptr<Impl> impl_;
};
} // namespace cupid::detail
