// Copyright (c) 2026 The CupidCoin developers. Distributed under the MIT license.
#pragma once
#include <cstdint>
#include <optional>

namespace cupid {
/** Logical results of one private-index collection. File byte counts come
 * from SQLite page accounting; freed pages may remain allocated for reuse.
 */
struct IndexCollectionReport {
    std::uint64_t roots_verified = 0;
    std::uint64_t nodes_retained = 0;
    std::uint64_t nodes_removed = 0;
    std::uint64_t file_bytes_before = 0;
    std::uint64_t file_bytes_after = 0;
    std::uint64_t reusable_bytes_before = 0;
    std::uint64_t reusable_bytes_after = 0;
};

/** Each engaged result describes a separate committed private transaction.
 * The indexes are collected independently; no primary chain state is changed.
 */
struct PrivateIndexCollectionReport {
    std::optional<IndexCollectionReport> owner;
    std::optional<IndexCollectionReport> metadata;
};
} // namespace cupid
